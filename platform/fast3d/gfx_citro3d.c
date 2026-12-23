/*
 * Backend de render citro3d (PICA200) para Golden Balloon en Nintendo 3DS.
 *
 * Implementa struct GfxRenderingAPI (gfx_rendering_api.h). El frontend
 * gfx_pc_dkr.c interpreta las display lists de la N64 y entrega triángulos ya
 * transformados; este archivo los dibuja con citro3d.
 *
 * Cómo se traduce el "color combiner" de la N64
 * ---------------------------------------------
 * La N64 calcula, por ciclo y por canal (color / alfa):  (A - B) * C + D.
 * La PICA200 no tiene shaders de píxel; tiene 6 etapas TEV fijas con
 * operaciones como REPLACE, MODULATE, ADD, SUBTRACT, MULTIPLY_ADD e
 * INTERPOLATE, y 3 fuentes por etapa (color del vértice, texturas 0/1,
 * una constante por etapa, el resultado anterior y un búfer).
 *
 * El frontend manda por vértice hasta 7 "entradas" (PRIM, SHADE, ENV...).
 * Casi siempre solo SHADE cambia entre vértices; las demás son iguales en
 * todo el lote. Así que en cada dibujado:
 *   1. La entrada que varía va al color del vértice (GPU_PRIMARY_COLOR).
 *   2. Las que no varían se convierten en constantes calculadas en la CPU.
 *   3. Cada (A-B)*C+D se simplifica (sumas/restas de constantes en la CPU) y
 *      se reparte en 1-3 etapas TEV con, como mucho, una constante por etapa.
 *
 * Limitaciones de esta primera versión (para ir corrigiendo con fotos):
 *   - Niebla: no se dibuja todavía.
 *   - Si varias entradas cambian a la vez por vértice, solo se usa una.
 *   - (A-B) negativo en el caso general se recorta a 0 (la TEV satura).
 */
#ifdef __3DS__

#include <3ds.h>
#include <citro3d.h>

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfx_rendering_api.h"
#include "gfx_cc.h"

#include "dkr_shbin.h" /* generado por el Makefile a partir de dkr.v.pica */

/* Orientación vertical de las texturas: 1 = correcto (probado en New 3DS,
 * con 0 los textos y retratos salían invertidos). */
#ifndef C3D_TEX_FLIP_V
#define C3D_TEX_FLIP_V 1
#endif

/* Tamaño de la pantalla superior en horizontal. */
#define TOP_W 400
#define TOP_H 240

#define DISPLAY_TRANSFER_FLAGS                                            \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) |                \
     GX_TRANSFER_RAW_COPY(0) | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | \
     GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |                        \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

/* ===== Estado global ===================================================== */
static C3D_RenderTarget *s_target;
static DVLB_s *s_dvlb;
static shaderProgram_s s_program;
static shaderProgram_s s_programGpu; /* DVLE[1]: vértices por GPU */
static int s_uLocPost;
static bool s_inFrame;
static bool s_ready;

/* ---- Pantalla inferior (HUD: minimapa y objeto sobre fondo de nubes) ---- */
#define BOT_W 320
#define BOT_H 240
/* El HUD se compone para 400x240; en la pantalla inferior (320x240) se
 * reduce de forma uniforme: ancho 400 -> 320 y alto 240 -> 192. */
#define BOT_Y_SCALE 0.8f
extern int g_p3dsBottomHud;       /* main_3ds.c: 1 = HUD en la pantalla inferior */
extern void (*g_dkr3dsScreenHook)(int bottom);
extern void (*g_dkr3dsZoomHook)(int cy, int z10);
static C3D_RenderTarget *s_targetBot;
static int s_screen;              /* 0 = superior, 1 = inferior */

/*
 * Cada elemento de la pantalla inferior (sección) se coloca y escala solo:
 * se mide el recuadro que ocupan sus vértices en una imagen y, desde la
 * siguiente, se centra en su zona (minimapa: mitad derecha; objeto: mitad
 * izquierda). Así funciona con cualquier pista sin posiciones fijas.
 * Coordenadas en el espacio de la pantalla superior (-1..1), antes de la
 * reducción a la inferior.
 */
enum { SEC_NONE = 0, SEC_MINIMAP = 1, SEC_WEAPON = 2, SEC_PANEL = 3,
       SEC_BALLOON = 4, SEC_BALNUM = 5, SEC_STATUS = 6, SEC_RANKS = 7, SEC_COUNT = 8 };
static int s_ranksTtl;            /* 20/12: >0 = se dibujan las posiciones (aparta el objeto) */
typedef struct {
    float S, Tx, Ty;              /* transformación actual */
    float bx0, by0, bx1, by1;     /* recuadro medido en esta imagen */
    bool measured;
    bool haveFit;
} BottomSection;
static BottomSection s_sec[SEC_COUNT];
static int s_curSec;
static C3D_Tex s_bgTex;
static bool s_bgReady;
/* 19/12: el juego dibujó el menú multijugador en la pantalla de abajo
 * (marca 0x21): sin aplastar en vertical y sin la ventana propia. */
static bool s_botFull;
static bool s_netuiGame;
/* 19/12: zoom de un texto en la pantalla de abajo alrededor de la fila cy. */
static float s_zoom = 1.0f, s_zoomCy = 120.0f, s_zoomCx = 160.0f;
static int s_lastBlendMode = -1;  /* para restaurar tras dibujar el fondo */
static bool s_haveDepth;
static bool s_lastDepth[4];
static uint16_t s_lastZmode;

/* Búfer de vértices propio: pos(4) color(4) uv0(2) uv1(2) = 12 floats. */
#define VTX_FLOATS 12
#define VBO_MAX_VERTS (3 * 24000)
static float *s_vbo;
static int s_vboUsed; /* vértices usados este frame */

/* ===== Vértices por GPU (14/12/2026) =====================================
 * Búfer compacto: posición del juego sin transformar (x, y, z, 1 en int16),
 * color (4 bytes) y u/v S10.5 (2 x int16) = 16 bytes por vértice. La GPU
 * hace la transformación (shader dkr.v.pica, uniforms mvp/uvA/uvB/misc). */
#define VBO2_MAX_VERTS (3 * 12000)
static int16_t *s_vbo2;
static int s_vbo2Used;
/* 16/12: dibujos saltados porque el búfer de vértices de la imagen se llenó
 * (medidor "vbo=" en modo técnico): [0] normal, [1] compacto (GPU). */
uint32_t g_c3dVboFull[2];
static uint32_t s_vboFullLog[2];   /* lo mismo, para el registro (sin modo técnico) */
static int s_vboPeak[2];           /* máximo usado desde la última línea del registro */
static C3D_AttrInfo s_attrCpu, s_attrGpu;
static C3D_BufInfo s_bufCpu, s_bufGpu;
static int s_uLocMvp = -1, s_uLocUvA = -1, s_uLocUvB = -1, s_uLocMisc = -1;
static int s_vsMode = -1;      /* 0 = camino de la CPU, 1 = vértices por GPU, -1 = sin fijar */
static float s_gpuMvp[8][4];   /* matriz A (filas 0-3) y B (4-7) */
static float s_gpuUv[8];
static float s_gpuFarK;
static bool s_gpuMvpValid, s_gpuUvValid;
static int s_gpuCull = -1;
int g_c3dGpuVtxOk;             /* 1 = el shader tiene los uniforms nuevos */
uint64_t g_c3dTkBuild, g_c3dTkApply, g_c3dTkC3d;   /* medidor "mio:" */
uint32_t g_c3dNApply, g_c3dNCollide;
/*
 * ESTADO SIN REPETIR (14/12/2026). citro3d marca como "cambiado" todo lo que
 * se le pasa (C3D_TexBind, C3D_GetTexEnv, C3D_AlphaTest...) y en el siguiente
 * dibujo lo vuelve a escribir entero en la GPU, aunque sea igual. MEDIDO en
 * la 2DS: ~30 µs por C3D_DrawArrays. Aquí se recuerda lo último enviado y
 * solo se pasa a citro3d lo que de verdad cambia.
 *   s_texShadow  textura enlazada en cada unidad (y su "param" de muestreo)
 *   s_envShadow  las 6 etapas TEV;  s_bufShadow / s_atShadow  búfer y alfa
 * Quien toque citro3d por su cuenta (fondo, fps, ventana de red, subidas)
 * llama a c3d_shadow_reset().
 */
uint32_t g_c3dTexBinds, g_c3dTexBindSkip, g_c3dEnvWrites, g_c3dEnvSkip;
static const C3D_Tex *s_texShadow[2];
static u32 s_texParamShadow[2];
static C3D_TexEnv s_envShadow[6];
static bool s_envShadowOk;
static int s_bufShadow = -1, s_atShadow = -1;
static void c3d_shadow_reset(void) {
    s_texShadow[0] = s_texShadow[1] = NULL;
    s_envShadowOk = false;
    s_bufShadow = -1;
    s_atShadow = -1;
}
static void c3d_bind_tex(int unit, C3D_Tex *t) {
    if (s_texShadow[unit] == t && s_texParamShadow[unit] == t->param) {
        g_c3dTexBindSkip++;
        return;
    }
    C3D_TexBind(unit, t);
    s_texShadow[unit] = t;
    s_texParamShadow[unit] = t->param;
    g_c3dTexBinds++;
}
uint32_t g_c3dGpuDraws, g_c3dGpuVerts;
static void vs_cpu_mode(void);

/* ===== Shaders (combinaciones de la N64) ================================= */
struct ShaderProgram {
    uint64_t id0;
    uint32_t id1;
    struct CCFeatures cc;
    int num_floats;
    int off_tex[2];
    int off_inputs;
    int input_size; /* 3 (rgb) o 4 (rgb + alfa) */
    struct ShaderProgram *next;
};

static struct ShaderProgram *s_shaderList;
static struct ShaderProgram *s_curShader;

/* ===== Texturas ========================================================== */
typedef struct {
    C3D_Tex tex;
    bool alive;   /* id reservado */
    bool loaded;  /* tiene datos */
    uint32_t gen; /* cambia en cada subida/borrado (escenario compilado) */
} TexSlot;

static TexSlot *s_tex;
static uint32_t s_texCap;
static uint32_t s_texNext = 1; /* 0 = "sin textura" */
static uint32_t s_boundTex[2];
static int s_lastTile;

/* ===== Estado de dibujo ================================================== */
static bool s_alphaBlend;

/*
 * Modos de prueba (se cambian tocando la pantalla inferior, ver
 * platform_3ds.c). Sirven para encontrar la convención correcta de los
 * recuadros 3D de los menús sin recompilar.
 *   g_c3dViewportMode: 0 = origen arriba (fx = y), 1 = origen abajo
 *   g_c3dScissorMode:  0 = origen arriba,          1 = origen abajo
 *   g_c3dScissorOff:   1 = sin recorte
 */
int g_c3dViewportMode = 0;
int g_c3dScissorMode = 0;
int g_c3dScissorOff = 0;
/* 1 = filtrado nítido (vecino más cercano) en todas las texturas. */
int g_c3dForceNearest = 0;

static int s_lastVp[4] = { -1, -1, -1, -1 };
static int s_lastSc[4] = { -1, -1, -1, -1 };
static bool s_haveVp, s_haveSc;

/* Registro de recuadros distintos de pantalla completa (máx. 12). */
static unsigned s_vpLogs;
static void log_rect(const char *what, int x, int y, int w, int h) {
    if (s_vpLogs >= 0) return; /* desactivado: ya no hace falta */
    if (x == 0 && y == 0 && w == TOP_W && h == TOP_H) return;
    s_vpLogs++;
    printf("[%s] x=%d y=%d w=%d h=%d\n", what, x, y, w, h);
}

static void apply_viewport(void);
static void apply_scissor(void);

/* Medidor de rendimiento (lo lee platform_3ds.c). Tiempos en ticks de CPU. */
uint64_t g_c3dTicksBegin;   /* esperando a la GPU en C3D_FrameBegin   */
uint64_t g_c3dTicksRender;  /* desde FrameBegin hasta FrameEnd (CPU)  */
uint64_t g_c3dTicksEnd;     /* dentro de C3D_FrameEnd                 */
uint32_t g_c3dDraws;        /* llamadas de dibujo                     */
uint32_t g_c3dTris;         /* triángulos                             */
uint64_t g_c3dTicksDraw;    /* dentro de c3d_draw_triangles (mi parte) */
uint32_t g_c3dFrames;       /* recorridos de display list (start_frame)*/
uint32_t g_c3dTevBuilds;    /* combinadores reconstruidos              */
static uint64_t s_tFrameStart;

/* Lo llama platform_3ds.c al cambiar un modo: reaplica lo último. */
static void apply_filter_all(void);
void gfx_citro3d_debug_reapply(void) {
    s_vpLogs = 0;
    apply_filter_all();
    apply_viewport();
    apply_scissor();
}

/* ======================================================================== */
/*  Utilidades                                                             */
/* ======================================================================== */
static inline float clampf01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline u32 rgba_to_c3d(const float v[4]) {
    /* citro3d espera 0xAABBGGRR. */
    u32 r = (u32)(clampf01(v[0]) * 255.0f + 0.5f);
    u32 g = (u32)(clampf01(v[1]) * 255.0f + 0.5f);
    u32 b = (u32)(clampf01(v[2]) * 255.0f + 0.5f);
    u32 a = (u32)(clampf01(v[3]) * 255.0f + 0.5f);
    return r | (g << 8) | (b << 16) | (a << 24);
}

static uint32_t next_pow2(uint32_t v) {
    uint32_t p = 8;
    while (p < v && p < 1024) p <<= 1;
    return p;
}

/* ======================================================================== */
/*  Compilador de combinadores N64 -> etapas TEV                           */
/* ======================================================================== */
enum SrcKind { SK_K, SK_VERT, SK_T0, SK_T0A, SK_T1, SK_T1A, SK_COMB, SK_PREV };

typedef struct {
    int kind;
    float v[4]; /* solo para SK_K (en alfa se usa v[3]) */
} Src;

enum StepFunc { SF_REPLACE, SF_MODULATE, SF_ADD, SF_SUBTRACT, SF_MULADD, SF_INTERP };

typedef struct {
    int alpha;   /* 0 = paso de color (rgb), 1 = paso de alfa */
    int func;
    int nsrc;
    Src src[3];
} Step;

#define MAX_STEPS 16
typedef struct {
    Step s[MAX_STEPS];
    int n;
    int overflow;
} StepList;

static Src mkK(float r, float g, float b, float a) {
    Src s;
    s.kind = SK_K;
    s.v[0] = r; s.v[1] = g; s.v[2] = b; s.v[3] = a;
    return s;
}
static Src mkS(int kind) {
    Src s;
    memset(&s, 0, sizeof(s));
    s.kind = kind;
    return s;
}

static bool isK(const Src *s) { return s->kind == SK_K; }

static bool k_is(const Src *s, float val, int alpha) {
    if (!isK(s)) return false;
    if (alpha) return fabsf(s->v[3] - val) < 0.002f;
    return fabsf(s->v[0] - val) < 0.002f && fabsf(s->v[1] - val) < 0.002f &&
           fabsf(s->v[2] - val) < 0.002f;
}

static bool src_same(const Src *a, const Src *b, int alpha) {
    if (a->kind != b->kind) return false;
    if (a->kind != SK_K) return true;
    if (alpha) return fabsf(a->v[3] - b->v[3]) < 0.002f;
    return fabsf(a->v[0] - b->v[0]) < 0.002f && fabsf(a->v[1] - b->v[1]) < 0.002f &&
           fabsf(a->v[2] - b->v[2]) < 0.002f;
}

/* Operaciones con constantes (sin recortar: la N64 admite negativos). */
static Src k_sub(const Src *a, const Src *b) {
    return mkK(a->v[0] - b->v[0], a->v[1] - b->v[1], a->v[2] - b->v[2], a->v[3] - b->v[3]);
}
static Src k_mul(const Src *a, const Src *b) {
    return mkK(a->v[0] * b->v[0], a->v[1] * b->v[1], a->v[2] * b->v[2], a->v[3] * b->v[3]);
}
static Src k_add(const Src *a, const Src *b) {
    return mkK(a->v[0] + b->v[0], a->v[1] + b->v[1], a->v[2] + b->v[2], a->v[3] + b->v[3]);
}
static Src k_one_minus(const Src *a) {
    return mkK(1.0f - a->v[0], 1.0f - a->v[1], 1.0f - a->v[2], 1.0f - a->v[3]);
}
static Src k_neg(const Src *a) {
    return mkK(-a->v[0], -a->v[1], -a->v[2], -a->v[3]);
}
/* ¿La constante es mayoritariamente negativa en este canal? */
static bool k_negative(const Src *a, int alpha) {
    if (alpha) return a->v[3] < 0.0f;
    return (a->v[0] + a->v[1] + a->v[2]) < 0.0f;
}

static void push(StepList *L, int alpha, int func, int nsrc, Src a, Src b, Src c) {
    Step *st;
    if (L->n >= MAX_STEPS) { L->overflow = 1; return; }
    st = &L->s[L->n++];
    st->alpha = alpha;
    st->func = func;
    st->nsrc = nsrc;
    st->src[0] = a;
    st->src[1] = b;
    st->src[2] = c;
}

/* Emite "valor = X" (una sola fuente). */
static void emit_replace(StepList *L, int alpha, Src x) {
    if (isK(&x)) x = mkK(clampf01(x.v[0]), clampf01(x.v[1]), clampf01(x.v[2]), clampf01(x.v[3]));
    push(L, alpha, SF_REPLACE, 1, x, x, x);
}

/* Emite X*Y + Z, donde como mucho una de las tres es constante, o bien
 * las reparte en dos pasos si hay dos constantes. Ninguna constante negativa
 * llega aquí salvo como Z (se convierte en resta). */
static void emit_muladd(StepList *L, int alpha, Src x, Src y, Src z) {
    int nk = isK(&x) + isK(&y) + isK(&z);
    if (isK(&z) && k_negative(&z, alpha)) {
        Src nz = k_neg(&z);
        /* X*Y - |Z| */
        push(L, alpha, SF_MODULATE, 2, x, y, y);
        push(L, alpha, SF_SUBTRACT, 2, mkS(SK_PREV), nz, nz);
        return;
    }
    if (isK(&z) && k_is(&z, 0.0f, alpha)) {
        push(L, alpha, SF_MODULATE, 2, x, y, y);
        return;
    }
    if (nk <= 1) {
        push(L, alpha, SF_MULADD, 3, x, y, z);
        return;
    }
    if (isK(&x) && isK(&y)) {
        /* Constante * constante + Z  ->  Z + K */
        Src k = k_mul(&x, &y);
        if (k_negative(&k, alpha)) {
            Src nk2 = k_neg(&k);
            push(L, alpha, SF_SUBTRACT, 2, z, nk2, nk2);
        } else {
            push(L, alpha, SF_ADD, 2, z, k, k);
        }
        return;
    }
    /* Una constante en X o Y y otra en Z: multiplicar y luego sumar. */
    push(L, alpha, SF_MODULATE, 2, x, y, y);
    push(L, alpha, SF_ADD, 2, mkS(SK_PREV), z, z);
}

/* Compila (A - B) * C + D para un canal. */
static void compile_channel(StepList *L, int alpha, Src A, Src B, Src C, Src D) {
    /* 1. Todo constante: se calcula aquí. */
    if (isK(&A) && isK(&B) && isK(&C) && isK(&D)) {
        Src ab = k_sub(&A, &B);
        Src r = k_mul(&ab, &C);
        r = k_add(&r, &D);
        emit_replace(L, alpha, r);
        return;
    }
    /* 2. C = 0 o A = B  ->  D */
    if (k_is(&C, 0.0f, alpha) || src_same(&A, &B, alpha)) {
        emit_replace(L, alpha, D);
        return;
    }
    /* 3. B = 0  ->  A*C + D */
    if (k_is(&B, 0.0f, alpha)) {
        if (k_is(&C, 1.0f, alpha)) {
            if (k_is(&D, 0.0f, alpha)) { emit_replace(L, alpha, A); return; }
            if (isK(&A) && isK(&D)) { emit_replace(L, alpha, k_add(&A, &D)); return; }
            push(L, alpha, SF_ADD, 2, A, D, D);
            return;
        }
        if (isK(&A) && isK(&C)) {
            Src k = k_mul(&A, &C);
            if (isK(&D)) { emit_replace(L, alpha, k_add(&k, &D)); return; }
            push(L, alpha, SF_ADD, 2, D, k, k);
            return;
        }
        emit_muladd(L, alpha, A, C, D);
        return;
    }
    /* 4. D = B  ->  INTERPOLATE(A, B, C) = A*C + B*(1-C) */
    if (src_same(&D, &B, alpha)) {
        int nk = isK(&A) + isK(&B) + isK(&C);
        if (nk <= 1) {
            push(L, alpha, SF_INTERP, 3, A, B, C);
            return;
        }
        if (isK(&A) && isK(&B)) {
            /* (A-B)*C + B con C variable */
            Src d = k_sub(&A, &B);
            if (k_negative(&d, alpha)) {
                Src nd = k_neg(&d);
                push(L, alpha, SF_MODULATE, 2, C, nd, nd);
                push(L, alpha, SF_SUBTRACT, 2, B, mkS(SK_PREV), mkS(SK_PREV));
            } else {
                push(L, alpha, SF_MODULATE, 2, C, d, d);
                push(L, alpha, SF_ADD, 2, mkS(SK_PREV), B, B);
            }
            return;
        }
        if (isK(&A) && isK(&C)) {
            /* A*C + B*(1-C) con B variable */
            Src omc = k_one_minus(&C);
            Src ac = k_mul(&A, &C);
            push(L, alpha, SF_MODULATE, 2, B, omc, omc);
            push(L, alpha, SF_ADD, 2, mkS(SK_PREV), ac, ac);
            return;
        }
        /* B y C constantes, A variable */
        {
            Src omc = k_one_minus(&C);
            Src bk = k_mul(&B, &omc);
            push(L, alpha, SF_MODULATE, 2, A, C, C);
            push(L, alpha, SF_ADD, 2, mkS(SK_PREV), bk, bk);
        }
        return;
    }
    /* 5. A y B constantes  ->  K*C + D  (K puede ser negativo) */
    if (isK(&A) && isK(&B)) {
        Src k = k_sub(&A, &B);
        if (isK(&C)) {
            Src kc = k_mul(&k, &C);
            if (k_negative(&kc, alpha)) {
                Src n = k_neg(&kc);
                push(L, alpha, SF_SUBTRACT, 2, D, n, n);
            } else {
                push(L, alpha, SF_ADD, 2, D, kc, kc);
            }
            return;
        }
        if (k_negative(&k, alpha)) {
            Src n = k_neg(&k);
            push(L, alpha, SF_MODULATE, 2, C, n, n);
            push(L, alpha, SF_SUBTRACT, 2, D, mkS(SK_PREV), mkS(SK_PREV));
            return;
        }
        emit_muladd(L, alpha, C, k, D);
        return;
    }
    /* 6. Caso general: (A-B) se satura a 0 en la TEV. */
    push(L, alpha, SF_SUBTRACT, 2, A, B, B);
    emit_muladd(L, alpha, mkS(SK_PREV), C, D);
}

/* ---- Conversión de una entrada del frontend a una fuente --------------- */
typedef struct {
    int varyRgb;    /* índice de entrada (1..7) que va en el color del vértice, o 0 */
    int varyAlpha;  /* idem para el alfa */
    float in[8][4]; /* valores del primer vértice por entrada (rgb + alfa) */
} InputInfo;

static Src resolve(const InputInfo *ii, int item, int alpha, int cycle) {
    switch (item) {
        case SHADER_0:      return mkK(0, 0, 0, 0);
        case SHADER_1:      return mkK(1, 1, 1, 1);
        case SHADER_TEXEL0: return mkS(SK_T0);
        case SHADER_TEXEL0A: return mkS(alpha ? SK_T0 : SK_T0A);
        case SHADER_TEXEL1: return mkS(SK_T1);
        case SHADER_TEXEL1A: return mkS(alpha ? SK_T1 : SK_T1A);
        case SHADER_COMBINED:
            return cycle > 0 ? mkS(SK_COMB) : mkK(0, 0, 0, 0);
        case SHADER_NOISE:  return mkK(0.5f, 0.5f, 0.5f, 0.5f);
        case SHADER_LOD_FRAC: return mkK(1, 1, 1, 1);
        default:
            if (item >= SHADER_INPUT_1 && item <= SHADER_INPUT_7) {
                int j = item;
                if (!alpha && ii->varyRgb == j) return mkS(SK_VERT);
                if (alpha && ii->varyAlpha == j) return mkS(SK_VERT);
                return mkK(ii->in[j][0], ii->in[j][1], ii->in[j][2], ii->in[j][3]);
            }
            return mkK(0, 0, 0, 0);
    }
}

/* ---- Paso a etapas TEV reales ------------------------------------------ */
static GPU_TEVSRC tev_src(const Src *s, bool combInBuffer) {
    switch (s->kind) {
        case SK_K:    return GPU_CONSTANT;
        case SK_VERT: return GPU_PRIMARY_COLOR;
        case SK_T0:
        case SK_T0A:  return GPU_TEXTURE0;
        case SK_T1:
        case SK_T1A:  return GPU_TEXTURE1;
        case SK_COMB: return combInBuffer ? GPU_PREVIOUS_BUFFER : GPU_PREVIOUS;
        default:      return GPU_PREVIOUS;
    }
}

static GPU_COMBINEFUNC tev_func(int f) {
    switch (f) {
        case SF_MODULATE: return GPU_MODULATE;
        case SF_ADD:      return GPU_ADD;
        case SF_SUBTRACT: return GPU_SUBTRACT;
        case SF_MULADD:   return GPU_MULTIPLY_ADD;
        case SF_INTERP:   return GPU_INTERPOLATE;
        default:          return GPU_REPLACE;
    }
}

static bool step_reads_prev(const Step *st) {
    int i;
    for (i = 0; i < st->nsrc; i++) {
        if (st->src[i].kind == SK_PREV) return true;
    }
    return false;
}

static bool step_const(const Step *st, float out[4], bool *has) {
    int i;
    for (i = 0; i < st->nsrc; i++) {
        if (st->src[i].kind == SK_K) {
            out[0] = st->src[i].v[0]; out[1] = st->src[i].v[1];
            out[2] = st->src[i].v[2]; out[3] = st->src[i].v[3];
            *has = true;
            return true;
        }
    }
    return false;
}

/* Rellena el lado rgb o alfa de una etapa a partir de un paso. */
static void apply_step(C3D_TexEnv *env, const Step *st, bool combInBuffer, u32 *constColor) {
    GPU_TEVSRC s[3];
    int i;
    float k[4] = { 0, 0, 0, 0 };
    bool hasK = false;
    for (i = 0; i < 3; i++) {
        const Src *src = &st->src[i < st->nsrc ? i : 0];
        s[i] = tev_src(src, combInBuffer);
    }
    step_const(st, k, &hasK);
    if (!st->alpha) {
        GPU_TEVOP_RGB o[3];
        for (i = 0; i < 3; i++) {
            const Src *src = &st->src[i < st->nsrc ? i : 0];
            o[i] = (src->kind == SK_T0A || src->kind == SK_T1A)
                       ? GPU_TEVOP_RGB_SRC_ALPHA : GPU_TEVOP_RGB_SRC_COLOR;
        }
        C3D_TexEnvSrc(env, C3D_RGB, s[0], s[1], s[2]);
        C3D_TexEnvOpRgb(env, o[0], o[1], o[2]);
        C3D_TexEnvFunc(env, C3D_RGB, tev_func(st->func));
        if (hasK) {
            float merged[4] = { k[0], k[1], k[2], 0 };
            u32 old = *constColor;
            merged[3] = (float)((old >> 24) & 0xFF) / 255.0f;
            *constColor = rgba_to_c3d(merged);
        }
    } else {
        C3D_TexEnvSrc(env, C3D_Alpha, s[0], s[1], s[2]);
        C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA,
                          GPU_TEVOP_A_SRC_ALPHA);
        C3D_TexEnvFunc(env, C3D_Alpha, tev_func(st->func));
        if (hasK) {
            *constColor = (*constColor & 0x00FFFFFFu) |
                          ((u32)(clampf01(k[3]) * 255.0f + 0.5f) << 24);
        }
    }
}

/* Etapa que deja pasar el canal sin tocarlo. */
static void passthrough(C3D_TexEnv *env, int alphaSide) {
    if (!alphaSide) {
        C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
        C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR,
                        GPU_TEVOP_RGB_SRC_COLOR);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
    } else {
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
        C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA,
                          GPU_TEVOP_A_SRC_ALPHA);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    }
}

static unsigned s_tevOverflowLogs;

/*
 * Construye y programa las etapas TEV para el dibujado actual.
 * cycle1End = número de pasos que pertenecen al ciclo 1 (para el búfer).
 */
static int s_lastBufMask;    /* último C3D_TexEnvBufUpdate (para la caché) */
static bool s_lastAlphaTest; /* último C3D_AlphaTest activado (para la caché) */

static void program_tev(const StepList *L, int cycle1Steps, bool needComb) {
    typedef struct { int rgb; int alp; } Stage; /* índices de paso, -1 = paso libre */
    Stage stg[8];
    int ns = 0;
    int i;
    int cycle1LastStage = -1;
    bool combInBuffer = false;

    /* Empaquetar: un paso rgb y uno de alfa comparten etapa si el segundo no
     * depende del resultado del primero. */
    for (i = 0; i < L->n; i++) {
        const Step *st = &L->s[i];
        bool merged = false;
        if (ns > 0) {
            Stage *last = &stg[ns - 1];
            bool sameCycle = (i < cycle1Steps) ==
                             ((last->rgb >= 0 ? last->rgb : last->alp) < cycle1Steps);
            if (sameCycle && !step_reads_prev(st)) {
                if (st->alpha && last->alp < 0) { last->alp = i; merged = true; }
                else if (!st->alpha && last->rgb < 0) { last->rgb = i; merged = true; }
            }
        }
        if (!merged) {
            if (ns >= 8) break;
            stg[ns].rgb = st->alpha ? -1 : i;
            stg[ns].alp = st->alpha ? i : -1;
            ns++;
        }
        if (i == cycle1Steps - 1) cycle1LastStage = ns - 1;
    }

    /* El resultado del ciclo 1 se guarda en el búfer de la TEV si el ciclo 2
     * lo necesita. El búfer solo puede tomarlo de las etapas 1 a 4. */
    if (needComb && cycle1LastStage >= 0) {
        if (cycle1LastStage == 0 && ns < 8) {
            /* Insertar una etapa de paso para poder guardar en el búfer. */
            memmove(&stg[2], &stg[1], sizeof(Stage) * (size_t)(ns - 1));
            stg[1].rgb = -1;
            stg[1].alp = -1;
            ns++;
            cycle1LastStage = 1;
        }
        if (cycle1LastStage >= 1 && cycle1LastStage <= 4) {
            combInBuffer = true;
        }
    }

    if (ns > 6) {
        if (s_tevOverflowLogs < 8) {
            s_tevOverflowLogs++;
            printf("[C3D] combinador necesita %d etapas (max 6), se recorta\n", ns);
        }
        ns = 6;
    }

    s_lastBufMask = combInBuffer ? (1 << (cycle1LastStage - 1)) : 0;
    C3D_TexEnvBufUpdate(C3D_Both, s_lastBufMask);

    for (i = 0; i < 6; i++) {
        C3D_TexEnv *env = C3D_GetTexEnv(i);
        C3D_TexEnvInit(env);
        if (i < ns) {
            u32 kc = 0xFF000000u;
            /* Pasos del ciclo 2 leen COMB desde el búfer solo si se guardó. */
            if (stg[i].rgb >= 0) {
                apply_step(env, &L->s[stg[i].rgb],
                           combInBuffer && stg[i].rgb >= cycle1Steps, &kc);
            } else {
                passthrough(env, 0);
            }
            if (stg[i].alp >= 0) {
                apply_step(env, &L->s[stg[i].alp],
                           combInBuffer && stg[i].alp >= cycle1Steps, &kc);
            } else {
                passthrough(env, 1);
            }
            C3D_TexEnvColor(env, kc);
        }
    }
}

/* Construye toda la combinación (1 o 2 ciclos) para el shader actual. */
static void build_combiner(const struct ShaderProgram *prg, const InputInfo *ii) {
    StepList L;
    int cycles = prg->cc.opt_2cyc ? 2 : 1;
    int cyc;
    int cycle1Steps = 0;
    bool needComb = false;

    memset(&L, 0, sizeof(L));
    for (cyc = 0; cyc < cycles; cyc++) {
        int ch;
        for (ch = 0; ch < 2; ch++) {
            Src A, B, C, D;
            int alpha = ch;
            if (alpha && !prg->cc.opt_alpha) {
                emit_replace(&L, 1, mkK(1, 1, 1, 1));
                continue;
            }
            A = resolve(ii, prg->cc.c[cyc][ch][0], alpha, cyc);
            B = resolve(ii, prg->cc.c[cyc][ch][1], alpha, cyc);
            C = resolve(ii, prg->cc.c[cyc][ch][2], alpha, cyc);
            D = resolve(ii, prg->cc.c[cyc][ch][3], alpha, cyc);
            if (cyc == 1 && (A.kind == SK_COMB || B.kind == SK_COMB ||
                             C.kind == SK_COMB || D.kind == SK_COMB)) {
                needComb = true;
            }
            compile_channel(&L, alpha, A, B, C, D);
        }
        if (cyc == 0) cycle1Steps = L.n;
    }
    if (cycles == 1) cycle1Steps = L.n;
    program_tev(&L, cycle1Steps, needComb);

    /* Bordes recortados (hojas, vallas): descartar píxeles casi transparentes. */
    if (prg->cc.opt_texture_edge && prg->cc.opt_alpha) {
        C3D_AlphaTest(true, GPU_GREATER, 77);
        s_lastAlphaTest = true;
    } else {
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        s_lastAlphaTest = false;
    }
}

/* ======================================================================== */
/*  API: shaders                                                           */
/* ======================================================================== */
static bool c3d_z_is_from_0_to_1(void) { return false; }

static void c3d_unload_shader(struct ShaderProgram *old_prg) { (void)old_prg; }

static void c3d_load_shader(struct ShaderProgram *new_prg) { s_curShader = new_prg; }

static struct ShaderProgram *c3d_lookup_shader(uint64_t id0, uint32_t id1) {
    struct ShaderProgram *p;
    for (p = s_shaderList; p != NULL; p = p->next) {
        if (p->id0 == id0 && p->id1 == id1) return p;
    }
    return NULL;
}

static struct ShaderProgram *c3d_create_and_load_new_shader(uint64_t id0, uint32_t id1) {
    struct ShaderProgram *p = (struct ShaderProgram *)calloc(1, sizeof(*p));
    int off = 4;
    int ti;
    if (p == NULL) return NULL;
    p->id0 = id0;
    p->id1 = id1;
    gfx_cc_get_features(id0, id1, &p->cc);
    if (p->cc.opt_world_pos) off += 3;
    if (p->cc.opt_dfdx_light) off += 6;
    for (ti = 0; ti < 2; ti++) {
        p->off_tex[ti] = -1;
        if (p->cc.used_textures[ti]) {
            p->off_tex[ti] = off;
            off += 2;
        }
    }
    if (p->cc.opt_fog) off += 4;
    p->off_inputs = off;
    p->input_size = p->cc.opt_alpha ? 4 : 3;
    off += p->cc.num_inputs * p->input_size;
    p->num_floats = off;
    p->next = s_shaderList;
    s_shaderList = p;
    s_curShader = p;
    return p;
}

static void c3d_shader_get_info(struct ShaderProgram *prg, uint8_t *num_inputs,
                                bool used_textures[2]) {
    *num_inputs = (uint8_t)prg->cc.num_inputs;
    used_textures[0] = prg->cc.used_textures[0];
    used_textures[1] = prg->cc.used_textures[1];
}

/* ======================================================================== */
/*  API: texturas                                                          */
/* ======================================================================== */
static uint32_t c3d_new_texture(void) {
    uint32_t id;
    if (s_texNext >= s_texCap) {
        uint32_t ncap = s_texCap ? s_texCap * 2 : 1024;
        TexSlot *n = (TexSlot *)realloc(s_tex, sizeof(TexSlot) * ncap);
        if (n == NULL) {
            printf("[C3D] sin memoria para texturas\n");
            return 0;
        }
        memset(n + s_texCap, 0, sizeof(TexSlot) * (ncap - s_texCap));
        s_tex = n;
        s_texCap = ncap;
    }
    id = s_texNext++;
    s_tex[id].alive = true;
    s_tex[id].loaded = false;
    return id;
}

static void c3d_delete_texture(uint32_t id) {
    if (id == 0 || id >= s_texNext) return;
    if (s_tex[id].loaded) C3D_TexDelete(&s_tex[id].tex);
    s_tex[id].loaded = false;
    s_tex[id].alive = false;
    s_tex[id].gen++;
    c3d_shadow_reset();
}

static void c3d_select_texture(int tile, uint32_t id) {
    if (tile < 0 || tile > 1) return;
    s_lastTile = tile;
    s_boundTex[tile] = id;
    if (id != 0 && id < s_texNext && s_tex[id].loaded) {
        c3d_bind_tex(tile, &s_tex[id].tex);
    }
}

/* Posición de un texel dentro de una textura de la PICA (bloques 8x8 en
 * orden Z / Morton). */
static inline u32 morton_offset(u32 x, u32 y, u32 w) {
    static const u8 lut[64] = {
         0,  1,  4,  5, 16, 17, 20, 21,
         2,  3,  6,  7, 18, 19, 22, 23,
         8,  9, 12, 13, 24, 25, 28, 29,
        10, 11, 14, 15, 26, 27, 30, 31,
        32, 33, 36, 37, 48, 49, 52, 53,
        34, 35, 38, 39, 50, 51, 54, 55,
        40, 41, 44, 45, 56, 57, 60, 61,
        42, 43, 46, 47, 58, 59, 62, 63,
    };
    u32 tile = (y >> 3) * (w >> 3) + (x >> 3);
    return tile * 64u + lut[(y & 7) * 8 + (x & 7)];
}

static void write_rgba_to_tex(u8 *dst, const uint8_t *rgba32_buf, int width, int height,
                              u32 tw, u32 th);

/* Medidor de tirones: tiempo total subiendo texturas (nunca se pone a 0). */
uint64_t g_p3dsTicksUpload;
static bool c3d_upload_texture_raw(const uint8_t *rgba32_buf, int width, int height);
static bool c3d_upload_texture(const uint8_t *rgba32_buf, int width, int height) {
    uint64_t t0 = svcGetSystemTick();
    bool r = c3d_upload_texture_raw(rgba32_buf, width, height);
    g_p3dsTicksUpload += svcGetSystemTick() - t0;
    return r;
}
static bool c3d_upload_texture_raw(const uint8_t *rgba32_buf, int width, int height) {
    uint32_t id = s_boundTex[s_lastTile];
    TexSlot *slot;
    u32 tw, th;
    u8 *dst;
    if (id == 0 || id >= s_texNext || width <= 0 || height <= 0) return false;
    slot = &s_tex[id];
    tw = next_pow2((uint32_t)width);
    th = next_pow2((uint32_t)height);
    if (slot->loaded && (slot->tex.width != tw || slot->tex.height != th)) {
        C3D_TexDelete(&slot->tex);
        slot->loaded = false;
    }
    if (!slot->loaded) {
        if (!C3D_TexInit(&slot->tex, (u16)tw, (u16)th, GPU_RGBA8)) {
            printf("[C3D] C3D_TexInit %ux%u falló\n", (unsigned)tw, (unsigned)th);
            return false;
        }
        slot->loaded = true;
    }
    slot->gen++;
    dst = (u8 *)slot->tex.data;
    write_rgba_to_tex(dst, rgba32_buf, width, height, tw, th);
    GSPGPU_FlushDataCache(slot->tex.data, slot->tex.size);
    c3d_shadow_reset();
    C3D_TexBind(s_lastTile, &slot->tex);
    return true;
}

static void write_rgba_to_tex(u8 *dst, const uint8_t *rgba32_buf, int width, int height,
                              u32 tw, u32 th) {
    u32 x, y;
    /* Copia con reescalado al vecino más cercano si el tamaño no es potencia
     * de 2 (las coordenadas UV del frontend están normalizadas, así que
     * estirar la imagen mantiene el mapeo). */
    for (y = 0; y < th; y++) {
        u32 sy = (y * (u32)height) / th;
#if C3D_TEX_FLIP_V
        u32 py = th - 1 - y;
#else
        u32 py = y;
#endif
        for (x = 0; x < tw; x++) {
            u32 sx = (x * (u32)width) / tw;
            const u8 *s = rgba32_buf + ((size_t)sy * (size_t)width + sx) * 4u;
            u8 *d = dst + morton_offset(x, py, tw) * 4u;
            d[0] = s[3]; /* A */
            d[1] = s[2]; /* B */
            d[2] = s[1]; /* G */
            d[3] = s[0]; /* R */
        }
    }
}

/* Al activar el modo nítido, se aplica a las texturas ya cargadas. Al
 * desactivarlo vuelven a lineal; el juego reajusta cada una al usarla. */
static void apply_filter_all(void) {
    uint32_t i;
    GPU_TEXTURE_FILTER_PARAM f = g_c3dForceNearest ? GPU_NEAREST : GPU_LINEAR;
    for (i = 1; i < s_texNext; i++) {
        if (s_tex[i].loaded) C3D_TexSetFilter(&s_tex[i].tex, f, f);
    }
    if (s_boundTex[0] && s_boundTex[0] < s_texNext && s_tex[s_boundTex[0]].loaded)
        C3D_TexBind(0, &s_tex[s_boundTex[0]].tex);
    if (s_boundTex[1] && s_boundTex[1] < s_texNext && s_tex[s_boundTex[1]].loaded)
        C3D_TexBind(1, &s_tex[s_boundTex[1]].tex);
    c3d_shadow_reset();
}

static GPU_TEXTURE_WRAP_PARAM cm_to_wrap(uint32_t cm) {
    if (cm & 2u) return GPU_CLAMP_TO_EDGE;      /* G_TX_CLAMP */
    if (cm & 1u) return GPU_MIRRORED_REPEAT;    /* G_TX_MIRROR */
    return GPU_REPEAT;
}

static void c3d_set_sampler_parameters(int tile, bool linear, uint32_t cms, uint32_t cmt) {
    uint32_t id;
    if (tile < 0 || tile > 1) return;
    id = s_boundTex[tile];
    if (id == 0 || id >= s_texNext || !s_tex[id].loaded) return;
    if (g_c3dForceNearest) linear = false;
    C3D_TexSetFilter(&s_tex[id].tex, linear ? GPU_LINEAR : GPU_NEAREST,
                     linear ? GPU_LINEAR : GPU_NEAREST);
    C3D_TexSetWrap(&s_tex[id].tex, cm_to_wrap(cms), cm_to_wrap(cmt));
    c3d_bind_tex(tile, &s_tex[id].tex);   /* solo si cambió textura o muestreo */
}

/* ======================================================================== */
/*  API: estado                                                            */
/* ======================================================================== */
static void c3d_set_depth_mode(bool depth_test, bool depth_update, bool depth_compare,
                               bool depth_source_prim, uint16_t zmode) {
    s_haveDepth = true;
    s_lastDepth[0] = depth_test; s_lastDepth[1] = depth_update;
    s_lastDepth[2] = depth_compare; s_lastDepth[3] = depth_source_prim;
    s_lastZmode = zmode;
    (void)depth_source_prim;
    if (depth_test || depth_update) {
        GPU_TESTFUNC f = depth_compare ? GPU_LEQUAL : GPU_ALWAYS;
        C3D_DepthTest(true, f, depth_update ? GPU_WRITE_ALL : GPU_WRITE_COLOR);
    } else {
        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    }
    /* ZMODE_DEC (0xC00): calcas sobre el suelo (sombras, marcas). Se acercan
     * un poco para que no parpadeen. */
    if (zmode == 0xC00) {
        C3D_DepthMap(true, -1.0f, -0.0003f);
    } else {
        C3D_DepthMap(true, -1.0f, 0.0f);
    }
}

/*
 * El frontend trabaja en horizontal (400x240, origen abajo-izquierda, como
 * OpenGL). El framebuffer de la pantalla superior es vertical (240x400), así
 * que se giran las coordenadas igual que gira la matriz "post".
 */
/* Escala y desplazamiento del viewport, aplicados en el shader (matriz
 * "post"). El juego usa viewports más grandes que la pantalla y con origen
 * negativo (p. ej. x=40 y=-40 w=320 h=320), que el viewport del hardware no
 * puede representar: recortarlos a 0 desplazaba el 3D de los menús. */
static float s_vpSx = 1.0f, s_vpBx = 0.0f, s_vpSy = 1.0f, s_vpBy = 0.0f;
static void set_post_matrix(void);

/* Viewport de tamaño 0 (p. ej. el cuadro del menú de pistas mientras carga):
 * en la N64 no se ve nada; antes aquí se dibujaba a pantalla completa. */
static bool s_vpEmpty;
static void apply_viewport(void) {
    float x, y, w, h;
    bool wasEmpty = s_vpEmpty;
    s_vpEmpty = s_haveVp && (s_lastVp[2] <= 0 || s_lastVp[3] <= 0);
    if (!s_haveVp || s_lastVp[2] <= 0 || s_lastVp[3] <= 0) {
        s_vpSx = 1.0f; s_vpBx = 0.0f; s_vpSy = 1.0f; s_vpBy = 0.0f;
    } else {
        x = (float)s_lastVp[0]; y = (float)s_lastVp[1];
        w = (float)s_lastVp[2]; h = (float)s_lastVp[3];
        s_vpSx = w / (float)TOP_W;
        s_vpBx = (2.0f * x + w) / (float)TOP_W - 1.0f;
        s_vpSy = h / (float)TOP_H;
        /* "y" cuenta desde arriba, en el mismo sentido que la Y de recorte
         * del frontend (modo 0, comprobado en la consola). */
        s_vpBy = (2.0f * y + h) / (float)TOP_H - 1.0f;
        if (g_c3dViewportMode) s_vpBy = -s_vpBy;
    }
    if (s_inFrame) set_post_matrix();
    if (s_inFrame && wasEmpty != s_vpEmpty) apply_scissor();
}

static void c3d_set_viewport(int x, int y, int width, int height) {
    s_lastVp[0] = x; s_lastVp[1] = y; s_lastVp[2] = width; s_lastVp[3] = height;
    s_haveVp = true;
    log_rect("VP", x, y, width, height);
    apply_viewport();
}

/* Recorte que no deja dibujar nada (invertido sobre toda la pantalla). */
static void scissor_block_all(void) {
    C3D_SetScissor(GPU_SCISSOR_INVERT, 0, 0, TOP_H, TOP_W);
}
static void apply_scissor(void) {
    int x, y, width, height, l, b, r, t;
    if (s_screen != 1 && !g_c3dScissorOff && s_vpEmpty) {
        scissor_block_all();
        return;
    }
    if (!s_haveSc) return;
    if (g_c3dScissorOff || s_screen == 1) {
        C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
        return;
    }
    x = s_lastSc[0]; y = s_lastSc[1]; width = s_lastSc[2]; height = s_lastSc[3];
    if (g_c3dScissorMode) {
        l = TOP_H - (y + height);
        r = TOP_H - y;
    } else {
        l = y;
        r = y + height;
    }
    b = TOP_W - (x + width);
    t = TOP_W - x;
    if (l < 0) l = 0;
    if (b < 0) b = 0;
    if (r > TOP_H) r = TOP_H;
    if (t > TOP_W) t = TOP_W;
    if (r <= l || t <= b) {
        /* Recorte vacío o fuera de pantalla: no dibujar nada. Antes se salía
         * sin tocar la GPU y seguía el recorte anterior (a veces la pantalla
         * entera): así se veía la pista a pantalla completa en el menú. */
        scissor_block_all();
        return;
    }
    C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)l, (u32)b, (u32)r, (u32)t);
}

static void c3d_set_scissor(int x, int y, int width, int height) {
    s_lastSc[0] = x; s_lastSc[1] = y; s_lastSc[2] = width; s_lastSc[3] = height;
    s_haveSc = true;
    log_rect("SC", x, y, width, height);
    apply_scissor();
}

static void c3d_set_blend_mode(enum GfxBlendMode mode) {
    s_lastBlendMode = (int)mode;
    s_alphaBlend = false;
    switch (mode) {
        case GFX_BLEND_MODULATE:
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           GPU_DST_COLOR, GPU_ZERO, GPU_DST_ALPHA, GPU_ZERO);
            break;
        case GFX_BLEND_ALPHA:
        case GFX_BLEND_ALPHA_COVERAGE:
        case GFX_BLEND_ALPHA_CVG_WRAP_STENCIL:
            s_alphaBlend = true;
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                           GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
            break;
        case GFX_BLEND_DISABLED:
        case GFX_BLEND_ALPHA_RDP_MEMORY:
        case GFX_BLEND_ALPHA_RDP_CVG_MEMORY:
        default:
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
            break;
    }
}

/* ======================================================================== */
/*  API: dibujo                                                            */
/* ======================================================================== */
static unsigned s_multiVaryLogs;

/* Caché del combinador: casi siempre se repite el mismo de un dibujo al
 * siguiente, y reprogramar las 6 etapas TEV en cada uno cuesta CPU. */
static bool s_tevCacheValid;
static const struct ShaderProgram *s_tevCachePrg;
static InputInfo s_tevCacheInputs;

/*
 * Caché de combinadores ya compilados (port de 3DS). En una carrera se
 * alternan unas pocas combinaciones entre objetos; antes se recompilaban
 * ~240 veces por imagen. Cada entrada guarda las 6 etapas TEV listas para
 * copiar. La clave es el shader + los valores de las entradas, así que el
 * resultado es idéntico al de compilar.
 */
#define TEVC_SIZE 1024u   /* 14/12: 256 -> 1024 (medido: todos los nuevos chocaban) */
typedef struct {
    bool used;
    const struct ShaderProgram *prg;
    InputInfo ii;
    C3D_TexEnv env[6];
    int bufMask;
    bool alphaTest;
    uint32_t ser;   /* 14/12: cambia cada vez que la entrada se reescribe */
} TevCacheEntry;
static TevCacheEntry *s_tevc; /* se reserva en c3d_init */
static uint32_t s_tevcSer;
static TevCacheEntry *s_tevLastE;   /* entrada del combinador puesto ahora (o NULL) */

static uint32_t tevc_hash(const struct ShaderProgram *prg, const InputInfo *ii) {
    /* 14/12: por palabras de 32 bits (antes byte a byte: 136 vueltas). */
    const uint32_t *w = (const uint32_t *)ii;
    uint32_t h = 2166136261u ^ (uint32_t)(uintptr_t)prg;
    size_t i;
    for (i = 0; i < sizeof(*ii) / 4u; i++) h = (h ^ w[i]) * 16777619u;
    h ^= h >> 16;
    h ^= h >> 13;
    return h & (TEVC_SIZE - 1u);
}

static void tevc_apply(const TevCacheEntry *e) {
    int i;
    for (i = 0; i < 6; i++) {
        if (s_envShadowOk && memcmp(&s_envShadow[i], &e->env[i], sizeof(C3D_TexEnv)) == 0) {
            g_c3dEnvSkip++;
            continue;
        }
        C3D_SetTexEnv(i, (C3D_TexEnv *)&e->env[i]);
        s_envShadow[i] = e->env[i];
        g_c3dEnvWrites++;
    }
    s_envShadowOk = true;
    if (e->bufMask != s_bufShadow) {
        C3D_TexEnvBufUpdate(C3D_Both, e->bufMask);
        s_bufShadow = e->bufMask;
    }
    if ((int)e->alphaTest != s_atShadow) {
        if (e->alphaTest) C3D_AlphaTest(true, GPU_GREATER, 77);
        else C3D_AlphaTest(false, GPU_ALWAYS, 0);
        s_atShadow = e->alphaTest ? 1 : 0;
    }
}

/* ======================================================================== */
/*  Niebla (la hace la GPU, gratis para la CPU)                             */
/* ======================================================================== */
/*
 * En la N64 la niebla es fog = (z/w)*mul + offset (0..255) y se mezcla con
 * el color de niebla. La PICA tiene niebla por hardware con una tabla de 128
 * entradas indexada por la profundidad (0 = cerca, 1 = lejos, ver
 * set_post_matrix). profundidad d -> z/w = 2d - 1. En la tabla de la PICA
 * 1 = sin niebla, 0 = todo color de niebla.
 */
static C3D_FogLut s_fogLut;
static int s_fogOn = -1;
static bool s_fogLutValid;
static int16_t s_fogMul, s_fogOff;
static int s_fogLevel;
static u32 s_fogCol = 0xFFFFFFFFu;

static void c3d_fog_off(void) {
    if (s_fogOn != 0) {
        C3D_FogGasMode(GPU_NO_FOG, GPU_PLAIN_DENSITY, false);
        s_fogOn = 0;
    }
}

/* Fuerza de la niebla por nivel (A + tocar): 1 = como la fórmula N64. */
static float fog_level_k(int level) {
    switch (level) {
        case 2: return 1.5f;
        case 3: return 2.0f;
        default: return 1.0f;
    }
}

/* level: 0 = sin niebla; 1..3 = fuerza (ver fog_level_k). */
static int s_fogArgLevel; static uint32_t s_fogArgRgb; static int16_t s_fogArgMul, s_fogArgOff;
void gfx_citro3d_set_fog(int level, uint32_t rgb, int16_t mul, int16_t off) {
    s_fogArgLevel = level; s_fogArgRgb = rgb; s_fogArgMul = mul; s_fogArgOff = off;
    if (level <= 0 || s_screen == 1) { c3d_fog_off(); return; }
    if (!s_fogLutValid || mul != s_fogMul || off != s_fogOff || level != s_fogLevel) {
        const float k = fog_level_k(level);
        float d[256];
        int i;
        for (i = 0; i < 128; i++) {
            /* Niebla N64 sin recortar en los dos bordes de la entrada. */
            float zn0 = 2.0f * ((float)i / 128.0f) - 1.0f;
            float zn1 = 2.0f * ((float)(i + 1) / 128.0f) - 1.0f;
            float f0 = (zn0 * (float)mul + (float)off) * k;
            float f1 = (zn1 * (float)mul + (float)off) * k;
            float vL, diff;
            if (f0 <= 0.0f && f1 <= 0.0f) {
                vL = 1.0f; diff = 0.0f;              /* sin niebla */
            } else if (f0 >= 255.0f && f1 >= 255.0f) {
                vL = 0.0f; diff = 0.0f;              /* niebla total */
            } else {
                /* Antes, si la niebla se llenaba dentro de una entrada, se
                 * seguía la rampa entera: al final de la entrada el valor
                 * quedaba por debajo de 0 y la GPU lo daba la vuelta
                 * (franja arcoíris en Star City, 25/11). Ahora siempre se
                 * recorta a 0..255 en los dos bordes: la tabla nunca sale de
                 * 0..1. */
                float c0 = f0 < 0.0f ? 0.0f : (f0 > 255.0f ? 255.0f : f0);
                float c1 = f1 < 0.0f ? 0.0f : (f1 > 255.0f ? 255.0f : f1);
                vL = 1.0f - c0 / 255.0f;
                diff = (c0 - c1) / 255.0f;
            }
            d[i] = vL;
            d[i + 128] = diff;
        }
        FogLut_FromArray(&s_fogLut, d);
        C3D_FogLutBind(&s_fogLut);
        s_fogMul = mul; s_fogOff = off; s_fogLevel = level; s_fogLutValid = true;
    }
    if (rgb != s_fogCol) { C3D_FogColor(rgb); s_fogCol = rgb; }
    if (s_fogOn != 1) {
        C3D_FogGasMode(GPU_FOG, GPU_PLAIN_DENSITY, false);
        s_fogOn = 1;
    }
}

static void c3d_draw_triangles_impl(float buf_vbo[], size_t buf_vbo_len, size_t num_tris);
static void c3d_tev_prepare(const struct ShaderProgram *prg, const InputInfo *iip);

static void c3d_draw_triangles(float buf_vbo[], size_t buf_vbo_len, size_t num_tris) {
    uint64_t t0 = svcGetSystemTick();
    c3d_draw_triangles_impl(buf_vbo, buf_vbo_len, num_tris);
    g_c3dTicksDraw += svcGetSystemTick() - t0;
}

static void c3d_draw_triangles_impl(float buf_vbo[], size_t buf_vbo_len, size_t num_tris) {
    const struct ShaderProgram *prg = s_curShader;
    InputInfo ii;
    size_t nverts = num_tris * 3u;
    size_t stride;
    size_t v;
    int j, ti;
    int varyRgbCount = 0, varyAlphaCount = 0;
    float *out;

    if (!s_inFrame || prg == NULL || num_tris == 0) return;
    stride = (size_t)prg->num_floats;
    if (stride == 0 || buf_vbo_len < nverts * stride) return;
    if (s_vboUsed + (int)nverts > VBO_MAX_VERTS) {
        static bool warned;
        if (!warned) { warned = true; printf("[C3D] búfer de vértices lleno\n"); }
        g_c3dVboFull[0]++; s_vboFullLog[0]++;
        return;
    }

    /* 1. ¿Qué entradas cambian entre vértices? */
    memset(&ii, 0, sizeof(ii));
    for (j = 0; j < prg->cc.num_inputs && j < 7; j++) {
        const float *base = buf_vbo + prg->off_inputs + j * prg->input_size;
        bool rgbVar = false, aVar = false;
        ii.in[j + 1][0] = base[0];
        ii.in[j + 1][1] = base[1];
        ii.in[j + 1][2] = base[2];
        ii.in[j + 1][3] = prg->input_size == 4 ? base[3] : 1.0f;
        ii.in[j + 1][3] = prg->input_size == 4 ? base[3] : 1.0f;
        for (v = 1; v < nverts && !(rgbVar && aVar); v++) {
            const float *p = buf_vbo + v * stride + prg->off_inputs + j * prg->input_size;
            if (!rgbVar && (fabsf(p[0] - base[0]) > 0.003f || fabsf(p[1] - base[1]) > 0.003f ||
                            fabsf(p[2] - base[2]) > 0.003f)) rgbVar = true;
            if (!aVar && prg->input_size == 4 && fabsf(p[3] - base[3]) > 0.003f) aVar = true;
        }
        /* Si en el alfa del combinador se usa el rgb de la entrada (p. ej.
         * SHADE_ALPHA replicado), igual sirve el mismo valor. */
        if (rgbVar) { varyRgbCount++; if (ii.varyRgb == 0) ii.varyRgb = j + 1; }
        if (aVar)   { varyAlphaCount++; if (ii.varyAlpha == 0) ii.varyAlpha = j + 1; }
    }
    if ((varyRgbCount > 1 || varyAlphaCount > 1) && s_multiVaryLogs < 8) {
        s_multiVaryLogs++;
        printf("[C3D] %d/%d entradas variables, se usa solo una\n",
               varyRgbCount, varyAlphaCount);
    }
    /* Si ninguna entrada varía pero el combinador usa SHADE, sigue funcionando:
     * se trata como constante. */

    /* Medir el recuadro de la sección de la pantalla inferior. */
    if (s_screen == 1 && s_curSec != SEC_NONE) {
        BottomSection *b = &s_sec[s_curSec];
        for (v = 0; v < nverts; v++) {
            const float *in = buf_vbo + v * stride;
            float w = in[3], nx, ny;
            if (!(w > 0.0f)) continue;
            nx = (s_vpSx * in[0] + s_vpBx * w) / w;
            ny = (s_vpSy * in[1] + s_vpBy * w) / w;
            if (!b->measured) {
                b->bx0 = b->bx1 = nx; b->by0 = b->by1 = ny;
                b->measured = true;
            } else {
                if (nx < b->bx0) b->bx0 = nx;
                if (nx > b->bx1) b->bx1 = nx;
                if (ny < b->by0) b->by0 = ny;
                if (ny > b->by1) b->by1 = ny;
            }
        }
    }

    /* 2. Copiar los vértices al formato propio. */
    out = s_vbo + (size_t)s_vboUsed * VTX_FLOATS;
    for (v = 0; v < nverts; v++) {
        const float *in = buf_vbo + v * stride;
        float *o = out + v * VTX_FLOATS;
        o[0] = in[0]; o[1] = in[1]; o[2] = in[2]; o[3] = in[3];
        if (ii.varyRgb > 0) {
            const float *c = in + prg->off_inputs + (ii.varyRgb - 1) * prg->input_size;
            o[4] = c[0]; o[5] = c[1]; o[6] = c[2];
        } else {
            o[4] = o[5] = o[6] = 1.0f;
        }
        if (ii.varyAlpha > 0) {
            const float *c = in + prg->off_inputs + (ii.varyAlpha - 1) * prg->input_size;
            o[7] = c[3];
        } else {
            o[7] = 1.0f;
        }
        for (ti = 0; ti < 2; ti++) {
            if (prg->off_tex[ti] >= 0) {
                o[8 + ti * 2] = in[prg->off_tex[ti]];
                o[9 + ti * 2] = in[prg->off_tex[ti] + 1];
            } else {
                o[8 + ti * 2] = 0.0f;
                o[9 + ti * 2] = 0.0f;
            }
        }
    }

    /* 3. Programar el combinador (solo si cambió) y dibujar. */
    vs_cpu_mode();
    c3d_tev_prepare(prg, &ii);
    { uint64_t td0 = svcGetSystemTick();
      C3D_DrawArrays(GPU_TRIANGLES, s_vboUsed, (int)nverts);
      g_c3dTkC3d += svcGetSystemTick() - td0; }
    g_c3dDraws++;
    g_c3dTris += (uint32_t)num_tris;
    s_vboUsed += (int)nverts;
}

/* Medidor "mio:" (14/12): dentro de mi renderer, por imagen.
 *   comb  compilar combinadores nuevos (n = cuántos; ocup = la entrada de la
 *         caché ya tenía otro combinador = choque)
 *   aplic copiar uno de la caché (n)
 *   c3d   C3D_DrawArrays (citro3d escribe el estado cambiado y el dibujo) */
/* (las variables están arriba, junto a s_vbo2) */
/* Combinador TEV para este dibujo (caché: casi siempre se repite). */
static void c3d_tev_prepare(const struct ShaderProgram *prg, const InputInfo *iip) {
    if (!s_tevCacheValid || s_tevCachePrg != prg ||
        memcmp(&s_tevCacheInputs, iip, sizeof(*iip)) != 0) {
        TevCacheEntry *e = s_tevc ? &s_tevc[tevc_hash(prg, iip)] : NULL;
        uint64_t tt0 = svcGetSystemTick();
        if (e != NULL && e->used && e->prg == prg &&
            memcmp(&e->ii, iip, sizeof(*iip)) == 0) {
            tevc_apply(e);
            s_tevLastE = e;
            g_c3dNApply++;
            g_c3dTkApply += svcGetSystemTick() - tt0;
        } else {
            int k;
            if (e != NULL && e->used) g_c3dNCollide++;
            build_combiner(prg, iip);
            if (e != NULL) {
                e->used = true;
                e->prg = prg;
                e->ii = *iip;
                for (k = 0; k < 6; k++) e->env[k] = *C3D_GetTexEnv(k);
                e->bufMask = s_lastBufMask;
                e->alphaTest = s_lastAlphaTest;
                e->ser = ++s_tevcSer;
                s_tevLastE = e;
                memcpy(s_envShadow, e->env, sizeof(s_envShadow));
                s_envShadowOk = true;
            } else {
                s_envShadowOk = false;
                s_tevLastE = NULL;
            }
            s_bufShadow = s_lastBufMask;
            s_atShadow = s_lastAlphaTest ? 1 : 0;
            g_c3dTevBuilds++;
            g_c3dTkBuild += svcGetSystemTick() - tt0;
        }
        s_tevCachePrg = prg;
        s_tevCacheInputs = *iip;
        s_tevCacheValid = true;
    }
}

/* ---- Modo del shader de vértices ---------------------------------------
 * CPU: formato float (12 por vértice), mvp = identidad, sin escalas.
 * GPU: formato compacto (16 bytes), mvp/uv del lote, color/255 y caras
 * ocultas que descarta la propia GPU. Solo se reenvía lo que cambia. */
static void vs_cpu_mode(void) {
    C3D_FVec *u;
    if (s_vsMode == 0) return;
    (void)u;
    s_vsMode = 0;
    C3D_BindProgram(&s_program);
    C3D_SetAttrInfo(&s_attrCpu);
    C3D_SetBufInfo(&s_bufCpu);
    s_gpuMvpValid = false;
    s_gpuUvValid = false;
    if (s_gpuCull != 0) { C3D_CullFace(GPU_CULL_NONE); s_gpuCull = 0; }
}

extern int g_d3FarClamp;
static C3D_BufInfo s_bufGpu3;   /* escenario compilado (s_vbo3) */
static void c3dc_record(const int16_t *verts, size_t nverts, const InputInfo *ii,
                        const struct ShaderProgram *prg, const float uv[8], int cull);
static void vs_gpu_mode_b(const float mvp[8][4], const float uv[8], int cull, int which);
static void vs_gpu_mode(const float mvp[8][4], const float uv[8], int cull) {
    vs_gpu_mode_b(mvp, uv, cull, 1);
}
static void vs_gpu_mode_b(const float mvp[8][4], const float uv[8], int cull, int which) {
    /* misc = (color/255, plano lejano: z <= w*y + z, fuente de uv1 = uv0) */
    const float farK = g_d3FarClamp ? 0.9999f : 0.0f;
    if (s_vsMode != which) {
        if (s_vsMode != 1 && s_vsMode != 2) {
            C3D_BindProgram(&s_programGpu);
            C3D_SetAttrInfo(&s_attrGpu);
            C3D_FixedAttribSet(3, 0.0f, 0.0f, 0.0f, 0.0f);
            s_gpuFarK = -1.0f;
            s_gpuMvpValid = false;
            s_gpuUvValid = false;
        }
        s_vsMode = which;
        C3D_SetBufInfo(which == 2 ? &s_bufGpu3 : &s_bufGpu);
    }
    if (farK != s_gpuFarK) {
        s_gpuFarK = farK;
        C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uLocMisc, 1.0f / 255.0f, farK,
                      g_d3FarClamp ? 0.0f : 1.0e6f, 1.0f);
    }
    if (!s_gpuMvpValid || memcmp(s_gpuMvp, mvp, sizeof(s_gpuMvp)) != 0) {
        C3D_FVec *u = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, s_uLocMvp, 8);
        int r;
        for (r = 0; r < 8; r++) u[r] = FVec4_New(mvp[r][0], mvp[r][1], mvp[r][2], mvp[r][3]);
        memcpy(s_gpuMvp, mvp, sizeof(s_gpuMvp));
        s_gpuMvpValid = true;
    }
    if (!s_gpuUvValid || memcmp(s_gpuUv, uv, sizeof(s_gpuUv)) != 0) {
        C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uLocUvA, uv[0], uv[1], uv[2], uv[3]);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uLocUvB, uv[4], uv[5], uv[6], uv[7]);
        memcpy(s_gpuUv, uv, sizeof(s_gpuUv));
        s_gpuUvValid = true;
    }
    if (cull != s_gpuCull) {
        /* 1 = descartar las caras "de espaldas" (horario en coordenadas de
         * OpenGL, igual que el frontend), 2 = al revés (espejo). */
        C3D_CullFace(cull == 1 ? GPU_CULL_BACK_CCW : cull == 2 ? GPU_CULL_FRONT_CCW : GPU_CULL_NONE);
        s_gpuCull = cull;
    }
}

/* =====================================================================
 *  ESCENARIO COMPILADO (14/12/2026)
 * =====================================================================
 * El frontend graba los dibujos de un trozo de pista una vez (vértices en
 * s_vbo3, fijo en memoria lineal, + todo el estado de cada dibujo) y en las
 * imágenes siguientes los repite sin recorrer la lista del juego.
 *   gfx_c3dc_rec_begin / gfx_c3dc_rec_end   grabar (lo llama gfx_pc_dkr.c)
 *   gfx_c3dc_ok                             ¿siguen vivas sus texturas?
 *   gfx_c3dc_replay                         repetir con la matriz actual
 * Si se llena el búfer o la lista de dibujos, se vacía todo al empezar la
 * siguiente imagen (la GPU ya terminó la anterior) y cambia la "época": el
 * frontend vuelve a grabar. */
#define C3DC_VBO_VERTS 65536          /* 1 MB */
#define C3DC_MAX_RECS  6144   /* 14/12: + karts (A2.2) */
typedef struct {
    const struct ShaderProgram *prg;
    InputInfo ii;
    uint32_t tex[2], gen[2], param[2];
    bool depth[4];
    uint16_t zmode;
    int blend;
    int cull;
    float uv[8];
    int fogLevel; uint32_t fogRgb; int16_t fogMul, fogOff;
    int rgbIsAlpha;   /* color por vértice: rgb = alfa (lo usa el frontend en A2.2) */
    int first, count;
    /* 14/12: combinador ya resuelto (no entra en las comparaciones, que
     * llegan hasta "first"). Vale mientras tevE->ser == tevSer. */
    TevCacheEntry *tevE;
    uint32_t tevSer;
} C3dcRec;
static int16_t *s_vbo3;
static int s_vbo3Used;
static C3dcRec *s_c3dc;
static int s_c3dcN;
static bool s_c3dcRecOn, s_c3dcRecFail, s_c3dcResetPending;
static bool s_c3dcRecStateOnly;   /* A2.2: grabar solo el estado (sin vértices ni juntar) */
int g_d3RecRgbIsAlpha;            /* lo pone el frontend antes de cada dibujo compacto */
static int s_c3dcRecStart;
static uint32_t s_c3dcEpoch = 1;
uint32_t g_c3dcDraws, g_c3dcFull;

uint32_t gfx_c3dc_epoch(void) { return s_c3dcEpoch; }
int gfx_c3dc_vbo_kb(void) { return s_vbo3Used * 16 / 1024; }
int gfx_c3dc_recs(void) { return s_c3dcN; }

static bool c3dc_alloc(void) {
    if (s_vbo3 != NULL && s_c3dc != NULL) return true;
    if (!g_c3dGpuVtxOk) return false;
    if (s_vbo3 == NULL) {
        s_vbo3 = (int16_t *)linearAlloc(16u * C3DC_VBO_VERTS);
        if (s_vbo3 == NULL) { printf("[C3D] sin memoria para el escenario compilado\n"); return false; }
        BufInfo_Init(&s_bufGpu3);
        if (BufInfo_Add(&s_bufGpu3, s_vbo3, 16, 3, 0x210) < 0) {
            linearFree(s_vbo3); s_vbo3 = NULL; return false;
        }
    }
    if (s_c3dc == NULL) {
        s_c3dc = (C3dcRec *)malloc(sizeof(C3dcRec) * C3DC_MAX_RECS);
        if (s_c3dc == NULL) return false;
    }
    return true;
}

/* Al empezar una imagen: vaciar si se pidió (nadie usa ya esos vértices). */
static void c3dc_frame_start(void) {
    if (s_c3dcResetPending) {
        s_c3dcResetPending = false;
        s_vbo3Used = 0;
        s_c3dcN = 0;
        s_c3dcEpoch++;
    }
    s_c3dcRecOn = false;
}

int gfx_c3dc_rec_begin(void) {
    if (s_c3dcResetPending || !c3dc_alloc()) return 0;
    s_c3dcRecOn = true;
    s_c3dcRecStateOnly = false;
    s_c3dcRecFail = false;
    s_c3dcRecStart = s_c3dcN;
    return 1;
}

/* A2.2 (karts): grabar solo el estado de cada dibujo, uno por lote. */
int gfx_c3dc_rec_begin_state(void) {
    if (!gfx_c3dc_rec_begin()) return 0;
    s_c3dcRecStateOnly = true;
    return 1;
}

/* Devuelve 1 si la grabación es buena (*start, *count = sus dibujos). */
int gfx_c3dc_rec_end(int *start, int *count) {
    bool ok = s_c3dcRecOn && !s_c3dcRecFail;
    s_c3dcRecOn = false;
    if (!ok) {
        s_c3dcN = s_c3dcRecStart;  /* descartar (los vértices quedan hasta vaciar) */
        return 0;
    }
    *start = s_c3dcRecStart;
    *count = s_c3dcN - s_c3dcRecStart;
    return 1;
}

static void c3dc_record(const int16_t *verts, size_t nverts, const InputInfo *ii,
                        const struct ShaderProgram *prg, const float uv[8], int cull) {
    C3dcRec r;
    int u;
    if (!s_c3dcRecOn || s_c3dcRecFail) return;
    if (s_screen != 0 || s_vbo3 == NULL || s_c3dc == NULL) { s_c3dcRecFail = true; return; }
    if ((!s_c3dcRecStateOnly && s_vbo3Used + (int)nverts > C3DC_VBO_VERTS) || s_c3dcN >= C3DC_MAX_RECS) {
        /* lleno: se vacía todo en la próxima imagen */
        s_c3dcRecFail = true;
        s_c3dcResetPending = true;
        g_c3dcFull++;
        return;
    }
    memset(&r, 0, sizeof(r));
    r.prg = prg;
    r.ii = *ii;
    for (u = 0; u < 2; u++) {
        uint32_t id = s_boundTex[u];
        if (id != 0 && id < s_texNext && s_tex[id].loaded) {
            r.tex[u] = id;
            r.gen[u] = s_tex[id].gen;
            r.param[u] = s_tex[id].tex.param;
        }
    }
    memcpy(r.depth, s_lastDepth, sizeof(r.depth));
    r.zmode = s_lastZmode;
    r.blend = s_lastBlendMode;
    r.cull = cull;
    memcpy(r.uv, uv, sizeof(r.uv));
    r.fogLevel = s_fogArgLevel; r.fogRgb = s_fogArgRgb;
    r.fogMul = s_fogArgMul; r.fogOff = s_fogArgOff;
    r.rgbIsAlpha = g_d3RecRgbIsAlpha;
    if (s_c3dcRecStateOnly) {
        /* Solo estado: los vértices cambian en cada imagen (karts). */
        r.first = 0;
        r.count = (int)nverts;
        s_c3dc[s_c3dcN++] = r;
        return;
    }
    r.first = s_vbo3Used;
    r.count = (int)nverts;
    memcpy(s_vbo3 + (size_t)s_vbo3Used * 8, verts, nverts * 16u);
    GSPGPU_FlushDataCache(s_vbo3 + (size_t)s_vbo3Used * 8, nverts * 16u);
    s_vbo3Used += (int)nverts;
    /* Juntar con el anterior si todo el estado es igual y van seguidos. */
    if (s_c3dcN > s_c3dcRecStart) {
        C3dcRec *p = &s_c3dc[s_c3dcN - 1];
        if (p->first + p->count == r.first &&
            memcmp(p, &r, offsetof(C3dcRec, first)) == 0) {
            p->count += r.count;
            return;
        }
    }
    s_c3dc[s_c3dcN++] = r;
}

/* 14/12 diagnóstico "sok": por qué un grabado no vale. 0 época/vaciado,
 * 1 textura borrada o sin cargar, 2 textura reemplazada (gen distinta). */
uint32_t g_c3dcOkWhy[3];
int gfx_c3dc_ok(int start, int count, uint32_t epoch) {
    int i, u;
    if (epoch != s_c3dcEpoch || s_c3dcResetPending || s_c3dc == NULL) { g_c3dcOkWhy[0]++; return 0; }
    if (start < 0 || count <= 0 || start + count > s_c3dcN) return 0;
    for (i = start; i < start + count; i++) {
        const C3dcRec *r = &s_c3dc[i];
        for (u = 0; u < 2; u++) {
            uint32_t id = r->tex[u];
            if (id == 0) continue;
            if (id >= s_texNext || !s_tex[id].loaded) { g_c3dcOkWhy[1]++; return 0; }
            if (s_tex[id].gen != r->gen[u]) { g_c3dcOkWhy[2]++; return 0; }
        }
    }
    return 1;
}

/* Estado que el frontend cree puesto: se guarda antes de repetir dibujos
 * grabados y se restaura después (el frontend no se entera). */
static struct {
    const struct ShaderProgram *prg;
    bool depth[4];
    uint16_t zmode;
    bool haveDepth;
    int blend;
    uint32_t tex[2], param[2];
    bool on;
} s_c3dcSave;
static void c3dc_save(void) {
    int u;
    s_c3dcSave.prg = s_curShader;
    memcpy(s_c3dcSave.depth, s_lastDepth, sizeof(s_c3dcSave.depth));
    s_c3dcSave.zmode = s_lastZmode;
    s_c3dcSave.haveDepth = s_haveDepth;
    s_c3dcSave.blend = s_lastBlendMode;
    for (u = 0; u < 2; u++) {
        s_c3dcSave.tex[u] = s_boundTex[u];
        s_c3dcSave.param[u] = 0;
        if (s_boundTex[u] && s_boundTex[u] < s_texNext && s_tex[s_boundTex[u]].loaded)
            s_c3dcSave.param[u] = s_tex[s_boundTex[u]].tex.param;
    }
    s_c3dcSave.on = true;
}
extern int g_d3Fine;   /* gfx_pc_dkr.c: medidores finos solo en modo técnico */
#define C3TK() (g_d3Fine ? svcGetSystemTick() : 0)
uint64_t g_c3dcApTk[4];   /* medidor kest: 0 niebla, 1 profundidad+mezcla, 2 texturas, 3 combinador */
static void c3dc_apply(const C3dcRec *r) {
    int u;
    uint64_t a0 = C3TK(), a1, a2, a3;
    gfx_citro3d_set_fog(r->fogLevel, r->fogRgb, r->fogMul, r->fogOff);
    a1 = C3TK();
    if (!s_haveDepth || memcmp(s_lastDepth, r->depth, sizeof(r->depth)) != 0 ||
        s_lastZmode != r->zmode)
        c3d_set_depth_mode(r->depth[0], r->depth[1], r->depth[2], r->depth[3], r->zmode);
    if (s_lastBlendMode != r->blend && r->blend >= 0)
        c3d_set_blend_mode((enum GfxBlendMode)r->blend);
    a2 = C3TK();
    for (u = 0; u < 2; u++) {
        if (r->tex[u] == 0) continue;
        s_tex[r->tex[u]].tex.param = r->param[u];
        c3d_bind_tex(u, &s_tex[r->tex[u]].tex);
    }
    a3 = C3TK();
    s_curShader = (struct ShaderProgram *)r->prg;
    {
        C3dcRec *rw = (C3dcRec *)r;
        TevCacheEntry *e = rw->tevE;
        if (e != NULL && e->used && e->ser == rw->tevSer && e->prg == r->prg) {
            /* Rápido: sin huella ni comparar las entradas (136 bytes). */
            tevc_apply(e);
            s_tevLastE = e;
            s_tevCachePrg = r->prg;
            s_tevCacheInputs = r->ii;
            s_tevCacheValid = true;
            g_c3dNApply++;
        } else {
            c3d_tev_prepare(r->prg, &r->ii);
            rw->tevE = s_tevLastE;
            rw->tevSer = s_tevLastE != NULL ? s_tevLastE->ser : 0;
        }
    }
    g_c3dcApTk[0] += a1 - a0; g_c3dcApTk[1] += a2 - a1; g_c3dcApTk[2] += a3 - a2;
    g_c3dcApTk[3] += C3TK() - a3;
}
static void c3dc_restore(void) {
    int u;
    if (!s_c3dcSave.on) return;
    s_c3dcSave.on = false;
    s_curShader = (struct ShaderProgram *)s_c3dcSave.prg;
    if (s_c3dcSave.haveDepth && (memcmp(s_lastDepth, s_c3dcSave.depth, sizeof(s_c3dcSave.depth)) != 0 ||
                                 s_lastZmode != s_c3dcSave.zmode))
        c3d_set_depth_mode(s_c3dcSave.depth[0], s_c3dcSave.depth[1], s_c3dcSave.depth[2],
                           s_c3dcSave.depth[3], s_c3dcSave.zmode);
    if (s_c3dcSave.blend >= 0 && s_lastBlendMode != s_c3dcSave.blend)
        c3d_set_blend_mode((enum GfxBlendMode)s_c3dcSave.blend);
    for (u = 0; u < 2; u++) {
        uint32_t id = s_c3dcSave.tex[u];
        if (id && id < s_texNext && s_tex[id].loaded) {
            s_tex[id].tex.param = s_c3dcSave.param[u];
            c3d_bind_tex(u, &s_tex[id].tex);
        }
    }
}

void gfx_c3dc_replay(int start, int count, const float mvp[8][4]) {
    int i;
    uint64_t t0 = svcGetSystemTick();
    if (!s_inFrame || s_vbo3 == NULL) return;
    c3dc_save();
    for (i = start; i < start + count; i++) {
        const C3dcRec *r = &s_c3dc[i];
        c3dc_apply(r);
        vs_gpu_mode_b(mvp, r->uv, r->cull, 2);
        {
            uint64_t td0 = svcGetSystemTick();
            C3D_DrawArrays(GPU_TRIANGLES, r->first, r->count);
            g_c3dTkC3d += svcGetSystemTick() - td0;
        }
        g_c3dDraws++;
        g_c3dcDraws++;
        g_c3dTris += (uint32_t)(r->count / 3);
    }
    c3dc_restore();
    g_c3dTicksDraw += svcGetSystemTick() - t0;
}

/* ---- A2.2: estado grabado + vértices de ESTA imagen (karts) ---------- */
void gfx_c3dc_dyn_begin(void) { if (s_inFrame) c3dc_save(); }
void gfx_c3dc_dyn_end(void) { c3dc_restore(); }
/* Datos de un dibujo grabado que necesita el frontend para escribir vértices. */
int gfx_c3dc_rec_info(int idx, int *varyRgb, int *varyAlpha, int *rgbIsAlpha) {
    if (s_c3dc == NULL || idx < 0 || idx >= s_c3dcN) return 0;
    *varyRgb = s_c3dc[idx].ii.varyRgb;
    *varyAlpha = s_c3dc[idx].ii.varyAlpha;
    *rgbIsAlpha = s_c3dc[idx].rgbIsAlpha;
    return 1;
}
uint64_t g_c3dcDynTk[3];
/* ¿Dos dibujos grabados con exactamente el mismo estado? (medidor krep) */
int gfx_c3dc_same_state(int a, int b) {
    if (s_c3dc == NULL || a < 0 || b < 0 || a >= s_c3dcN || b >= s_c3dcN) return 0;
    return memcmp(&s_c3dc[a], &s_c3dc[b], offsetof(C3dcRec, first)) == 0;
}
void gfx_c3dc_dyn_draw(int idx, const int16_t *verts, size_t nverts, const float mvp[8][4]) {
    const C3dcRec *r;
    uint64_t t0 = svcGetSystemTick();
    if (!s_inFrame || s_c3dc == NULL || idx < 0 || idx >= s_c3dcN || nverts == 0) return;
    if (s_vbo2Used + (int)nverts > VBO2_MAX_VERTS) { g_c3dVboFull[1]++; s_vboFullLog[1]++; return; }
    r = &s_c3dc[idx];
    c3dc_apply(r);
    uint64_t t1 = C3TK();
    memcpy(s_vbo2 + (size_t)s_vbo2Used * 8, verts, nverts * 16u);
    vs_gpu_mode_b(mvp, r->uv, r->cull, 1);
    uint64_t t2 = svcGetSystemTick();
    {
        C3D_DrawArrays(GPU_TRIANGLES, s_vbo2Used, (int)nverts);
        g_c3dTkC3d += svcGetSystemTick() - t2;
    }
    {   /* medidor kenv: 0 estado grabado, 1 copia+uniforms, 2 C3D_DrawArrays */
        uint64_t t3 = C3TK();
        if (g_d3Fine) { g_c3dcDynTk[0] += t1 - t0; g_c3dcDynTk[1] += t2 - t1; g_c3dcDynTk[2] += t3 - t2; }
    }
    s_vbo2Used += (int)nverts;
    g_c3dDraws++;
    g_c3dcDraws++;
    g_c3dTris += (uint32_t)(nverts / 3);
    g_c3dTicksDraw += svcGetSystemTick() - t0;
}

/*
 * VÉRTICES POR GPU: el frontend manda los vértices tal cual los guarda el
 * juego (16 bytes) y la matriz del lote; la transformación, el recorte del
 * plano cercano y el descarte de caras ocultas los hace la GPU.
 *   mvp  filas de la matriz (ya con espejo y ampliación del viewport)
 *   uv   escala u, escala v, desplazamiento u, desplazamiento v (tex 0 y 1)
 *   cull 0 ninguna, 1 espaldas, 2 frente
 */
void gfx_citro3d_draw_gpu(const int16_t *verts, size_t nverts,
                          int varyRgb, int varyAlpha, const float in[8][4],
                          const float mvp[8][4], const float uv[8], int cull) {
    const struct ShaderProgram *prg = s_curShader;
    InputInfo ii;
    size_t v;
    uint64_t t0 = svcGetSystemTick();
    if (!s_inFrame || prg == NULL || nverts == 0 || !g_c3dGpuVtxOk) return;
    if (s_vbo2Used + (int)nverts > VBO2_MAX_VERTS) {
        static bool warned;
        if (!warned) { warned = true; printf("[C3D] búfer compacto lleno\n"); }
        g_c3dVboFull[1]++; s_vboFullLog[1]++;
        return;
    }
    memset(&ii, 0, sizeof(ii));
    ii.varyRgb = varyRgb;
    ii.varyAlpha = varyAlpha;
    memcpy(ii.in, in, sizeof(ii.in));

    if (s_screen == 1 && s_curSec != SEC_NONE) {
        /* Recuadro de la sección inferior: aquí hace falta la posición en
         * pantalla, así que se transforma en la CPU (pocos vértices). */
        BottomSection *b = &s_sec[s_curSec];
        for (v = 0; v < nverts; v++) {
            const int16_t *p = verts + v * 8;
            const int mb = p[3] == 4 ? 4 : 0;   /* matriz A o B */
            float x = p[0], y = p[1], z = p[2];
            float cx = mvp[mb + 0][0] * x + mvp[mb + 0][1] * y + mvp[mb + 0][2] * z + mvp[mb + 0][3];
            float cy = mvp[mb + 1][0] * x + mvp[mb + 1][1] * y + mvp[mb + 1][2] * z + mvp[mb + 1][3];
            float w  = mvp[mb + 3][0] * x + mvp[mb + 3][1] * y + mvp[mb + 3][2] * z + mvp[mb + 3][3];
            float nx, ny;
            if (!(w > 0.0f)) continue;
            nx = (s_vpSx * cx + s_vpBx * w) / w;
            ny = (s_vpSy * cy + s_vpBy * w) / w;
            if (!b->measured) {
                b->bx0 = b->bx1 = nx; b->by0 = b->by1 = ny;
                b->measured = true;
            } else {
                if (nx < b->bx0) b->bx0 = nx;
                if (nx > b->bx1) b->bx1 = nx;
                if (ny < b->by0) b->by0 = ny;
                if (ny > b->by1) b->by1 = ny;
            }
        }
    }

    memcpy(s_vbo2 + (size_t)s_vbo2Used * 8, verts, nverts * 16u);
    c3dc_record(verts, nverts, &ii, prg, uv, cull);
    vs_gpu_mode(mvp, uv, cull);
    c3d_tev_prepare(prg, &ii);
    { uint64_t td0 = svcGetSystemTick();
      C3D_DrawArrays(GPU_TRIANGLES, s_vbo2Used, (int)nverts);
      g_c3dTkC3d += svcGetSystemTick() - td0; }
    g_c3dDraws++;
    g_c3dGpuDraws++;
    g_c3dGpuVerts += (uint32_t)nverts;
    g_c3dTris += (uint32_t)(nverts / 3u);
    s_vbo2Used += (int)nverts;
    g_c3dTicksDraw += svcGetSystemTick() - t0;
}

/*
 * ESCRITURA DIRECTA: el frontend (gfx_pc_dkr.c) ya escribió los vértices en
 * nuestro formato (VTX_FLOATS = 12) y dice qué entrada cambia por vértice y el
 * valor de las fijas. Aquí solo se copian en bloque, se mide la sección de la
 * pantalla inferior y se programa el combinador.
 */
void gfx_citro3d_draw_direct(const float *verts, size_t nverts,
                             int varyRgb, int varyAlpha,
                             const float in[8][4]) {
    const struct ShaderProgram *prg = s_curShader;
    InputInfo ii;
    size_t v;
    uint64_t t0 = svcGetSystemTick();
    if (!s_inFrame || prg == NULL || nverts == 0) return;
    if (s_vboUsed + (int)nverts > VBO_MAX_VERTS) {
        static bool warned;
        if (!warned) { warned = true; printf("[C3D] búfer de vértices lleno\n"); }
        g_c3dVboFull[0]++; s_vboFullLog[0]++;
        return;
    }
    memset(&ii, 0, sizeof(ii));
    ii.varyRgb = varyRgb;
    ii.varyAlpha = varyAlpha;
    memcpy(ii.in, in, sizeof(ii.in));

    if (s_screen == 1 && s_curSec != SEC_NONE) {
        BottomSection *b = &s_sec[s_curSec];
        for (v = 0; v < nverts; v++) {
            const float *p = verts + v * VTX_FLOATS;
            float w = p[3], nx, ny;
            if (!(w > 0.0f)) continue;
            nx = (s_vpSx * p[0] + s_vpBx * w) / w;
            ny = (s_vpSy * p[1] + s_vpBy * w) / w;
            if (!b->measured) {
                b->bx0 = b->bx1 = nx; b->by0 = b->by1 = ny;
                b->measured = true;
            } else {
                if (nx < b->bx0) b->bx0 = nx;
                if (nx > b->bx1) b->bx1 = nx;
                if (ny < b->by0) b->by0 = ny;
                if (ny > b->by1) b->by1 = ny;
            }
        }
    }

    memcpy(s_vbo + (size_t)s_vboUsed * VTX_FLOATS, verts,
           nverts * VTX_FLOATS * sizeof(float));

    vs_cpu_mode();
    c3d_tev_prepare(prg, &ii);
    { uint64_t td0 = svcGetSystemTick();
      C3D_DrawArrays(GPU_TRIANGLES, s_vboUsed, (int)nverts);
      g_c3dTkC3d += svcGetSystemTick() - td0; }
    g_c3dDraws++;
    g_c3dTris += (uint32_t)(nverts / 3u);
    s_vboUsed += (int)nverts;
    g_c3dTicksDraw += svcGetSystemTick() - t0;
}

/* ======================================================================== */
/*  API: ciclo de vida                                                     */
/* ======================================================================== */
/* ===================================================================== */
/*  Pantalla inferior                                                    */
/* ===================================================================== */

/* Fondo de cielo con nubes (estilo de los menús del juego), generado una vez
 * al arrancar: degradado celeste y nubes blancas suaves. */
static float bg_smooth(float e0, float e1, float x) {
    float t = (x - e0) / (e1 - e0);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static uint32_t bg_rand_state = 0x9E3779B9u;
static float bg_rand(void) {
    bg_rand_state ^= bg_rand_state << 13;
    bg_rand_state ^= bg_rand_state >> 17;
    bg_rand_state ^= bg_rand_state << 5;
    return (float)(bg_rand_state & 0xFFFFu) / 65535.0f;
}

/* 0 = solo el degradado de cielo (las nubes dificultaban ver el mapa). */
#ifndef BG_WITH_CLOUDS
#define BG_WITH_CLOUDS 0
#endif

static bool make_cloud_background(void) {
    enum { W = 256, H = 256, NCLOUD = BG_WITH_CLOUDS ? 9 : 1, NBLOB = 6 };
    float cx[NCLOUD * NBLOB], cy[NCLOUD * NBLOB], cr[NCLOUD * NBLOB];
    uint8_t *img;
    int i, j, x, y, n = 0;

    for (i = 0; i < (BG_WITH_CLOUDS ? NCLOUD : 0); i++) {
        float bx = bg_rand() * (float)W;
        float by = 20.0f + bg_rand() * (float)(H - 40);
        float size = 14.0f + bg_rand() * 16.0f;
        for (j = 0; j < NBLOB; j++) {
            cx[n] = bx + (bg_rand() - 0.5f) * size * 3.2f;
            cy[n] = by + (bg_rand() - 0.5f) * size * 0.9f;
            cr[n] = size * (0.6f + bg_rand() * 0.6f);
            n++;
        }
    }
    img = (uint8_t *)malloc(W * H * 4);
    if (img == NULL) return false;
    for (y = 0; y < H; y++) {
        float t = (float)y / (float)(H - 1);
        /* Celeste arriba, casi blanco abajo. */
        float sr = 40.0f + t * 70.0f, sg = 115.0f + t * 60.0f, sb = 200.0f + t * 35.0f;
        for (x = 0; x < W; x++) {
            float cloud = 0.0f, shade = 0.0f;
            uint8_t *p = img + (y * W + x) * 4;
            for (i = 0; i < n; i++) {
                /* Se repite en horizontal para que el borde no corte nubes. */
                float dx = (float)x - cx[i];
                float dy = (float)y - cy[i];
                float d;
                if (dx > W / 2) dx -= W;
                if (dx < -W / 2) dx += W;
                d = sqrtf(dx * dx + dy * dy * 1.6f) / cr[i];
                if (d < 1.0f) {
                    float a = (1.0f - bg_smooth(0.55f, 1.0f, d)) * 0.8f;
                    if (a > cloud) cloud = a;
                    if (dy > 0.0f) shade += a * (dy / cr[i]) * 0.25f;
                }
            }
            if (shade > 0.35f) shade = 0.35f;
            {
                float cr2 = 245.0f - shade * 70.0f, cg = 248.0f - shade * 50.0f, cb = 255.0f - shade * 20.0f;
                p[0] = (uint8_t)(sr + (cr2 - sr) * cloud);
                p[1] = (uint8_t)(sg + (cg - sg) * cloud);
                p[2] = (uint8_t)(sb + (cb - sb) * cloud);
                p[3] = 255;
            }
        }
    }
    if (!C3D_TexInit(&s_bgTex, W, H, GPU_RGBA8)) {
        free(img);
        return false;
    }
    write_rgba_to_tex((u8 *)s_bgTex.data, img, W, H, W, H);
    GSPGPU_FlushDataCache(s_bgTex.data, s_bgTex.size);
    C3D_TexSetFilter(&s_bgTex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&s_bgTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    free(img);
    return true;
}

static void put_vtx(float *o, float x, float y, float u, float v) {
    o[0] = x; o[1] = y; o[2] = 0.0f; o[3] = 1.0f;
    o[4] = o[5] = o[6] = o[7] = 1.0f;
    o[8] = u; o[9] = v; o[10] = 0.0f; o[11] = 0.0f;
}

static void set_post_matrix(void);
static void c3d_set_blend_mode(enum GfxBlendMode mode);
static void c3d_set_depth_mode(bool depth_test, bool depth_update, bool depth_compare,
                               bool depth_source_prim, uint16_t zmode);

/* Dibuja el fondo de nubes en la pantalla inferior y deja todo el estado de
 * la GPU como lo espera el frontend. */
static void draw_bottom_background(void) {
    C3D_TexEnv *env;
    float *o;
    int i;
    if (s_vboUsed + 6 > VBO_MAX_VERTS) return;
    vs_cpu_mode();
    c3d_fog_off();
    C3D_FrameDrawOn(s_targetBot);
    C3D_SetViewport(0, 0, 240, 320);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    {
        /* Solo el giro de pantalla, sin viewport del juego. */
        C3D_FVec *u = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, s_uLocPost, 4);
        u[0] = FVec4_New(0.0f, 1.0f, 0.0f, 0.0f);
        u[1] = FVec4_New(-1.0f, 0.0f, 0.0f, 0.0f);
        u[2] = FVec4_New(0.0f, 0.0f, -0.5f, -0.5f);
        u[3] = FVec4_New(0.0f, 0.0f, 0.0f, 1.0f);
    }
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_TEXTURE0, GPU_TEXTURE0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    for (i = 1; i < 6; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
    C3D_TexEnvBufUpdate(C3D_Both, 0);
    C3D_TexBind(0, &s_bgTex);

    o = s_vbo + (size_t)s_vboUsed * VTX_FLOATS;
    put_vtx(o + 0 * VTX_FLOATS, -1.0f,  1.0f, 0.0f, 0.0f);
    put_vtx(o + 1 * VTX_FLOATS, -1.0f, -1.0f, 0.0f, 1.0f);
    put_vtx(o + 2 * VTX_FLOATS,  1.0f, -1.0f, 1.0f, 1.0f);
    put_vtx(o + 3 * VTX_FLOATS, -1.0f,  1.0f, 0.0f, 0.0f);
    put_vtx(o + 4 * VTX_FLOATS,  1.0f, -1.0f, 1.0f, 1.0f);
    put_vtx(o + 5 * VTX_FLOATS,  1.0f,  1.0f, 1.0f, 0.0f);
    C3D_DrawArrays(GPU_TRIANGLES, s_vboUsed, 6);
    s_vboUsed += 6;

    /* Volver a la pantalla superior con el estado del frontend. */
    C3D_FrameDrawOn(s_target);
    s_tevCacheValid = false;
    c3d_shadow_reset();
    if (s_boundTex[0] && s_boundTex[0] < s_texNext && s_tex[s_boundTex[0]].loaded)
        C3D_TexBind(0, &s_tex[s_boundTex[0]].tex);
    if (s_lastBlendMode >= 0) c3d_set_blend_mode((enum GfxBlendMode)s_lastBlendMode);
    if (s_haveDepth) c3d_set_depth_mode(s_lastDepth[0], s_lastDepth[1], s_lastDepth[2],
                                        s_lastDepth[3], s_lastZmode);
}

/* Llamado por el intérprete (marcas G_NOOP del HUD) con lo pendiente ya
 * enviado. 1 = pasar a la pantalla inferior, 0 = volver a la superior. */
/* Calcula la transformación de una sección a partir de lo medido. */
static void section_fit(int sec) {
    BottomSection *b = &s_sec[sec];
    float w, h, cx, cy, S, tcx, tcy, tw, th, a;
    if (sec == SEC_WEAPON && s_ranksTtl > 0) s_ranksTtl--;
    if (!b->measured) return;
    b->measured = false;
    w = b->bx1 - b->bx0;
    h = b->by1 - b->by0;
    if (w <= 0.001f || h <= 0.001f) return;
    cx = (b->bx0 + b->bx1) * 0.5f;
    cy = (b->by0 + b->by1) * 0.5f;
    if (sec == SEC_MINIMAP) {
        /* Mitad derecha: centro x=0.5; alto útil casi completo. */
        tcx = 0.5f; tcy = 0.0f;
        tw = 0.88f; th = 1.9f / BOT_Y_SCALE;
        S = tw / w;
        if (th / h < S) S = th / h;
        if (S > 3.0f) S = 3.0f;
        if (S < 1.0f) S = 1.0f;
    } else if (sec == SEC_PANEL) {
        /* Líneas de la aventura: mitad izquierda, debajo del globo, lo más
         * grandes que quepan (entre x1 y x3). Espacio visible: y de -1,25 a
         * 1,25 antes de la reducción a la pantalla inferior. */
        tcx = -0.5f; tcy = -0.2f;
        tw = 0.86f; th = 1.5f;
        S = tw / w;
        if (th / h < S) S = th / h;
        if (S > 3.0f) S = 3.0f;
        if (S < 1.0f) S = 1.0f;
    } else if (sec == SEC_STATUS) {
        /* Panel de estado de T.T. (New 3DS): mitad izquierda, lo más grande
         * que quepa (entre x1 y x3). Alto visible: -1,25 a 1,25. */
        tcx = -0.5f; tcy = 0.0f;
        tw = 0.90f; th = 2.2f;
        S = tw / w;
        if (th / h < S) S = th / h;
        if (S > 3.0f) S = 3.0f;
        if (S < 1.0f) S = 1.0f;
    } else if (sec == SEC_RANKS) {
        /* 20/12: posiciones: columna estrecha pegada al borde izquierdo, todo
         * el alto (con 8 corredores se achica; nunca más de 2x). */
        tcx = -0.86f; tcy = 0.0f;
        tw = 0.26f; th = 2.3f;
        S = tw / w;
        if (th / h < S) S = th / h;
        if (S > 2.0f) S = 2.0f;
        if (S < 0.4f) S = 0.4f;
        s_ranksTtl = 30;
    } else if (sec == SEC_BALLOON) {
        /* Icono de globo: arriba a la izquierda. */
        tcx = -0.80f; tcy = 0.80f;
        S = 1.7f;
    } else if (sec == SEC_BALNUM) {
        /* Número de globos: a la derecha del icono, alineado a la izquierda. */
        S = 2.6f;
        a = b->haveFit ? 0.25f : 1.0f;
        b->S  += (S - b->S) * a;
        b->Tx += ((-0.60f - S * b->bx0) - b->Tx) * a;
        b->Ty += ((0.80f - S * cy) - b->Ty) * a;
        b->haveFit = true;
        return;
    } else {
        /* Objeto: mitad izquierda, tamaño fijo (su animación se respeta).
         * 20/12: con la columna de posiciones, un poco más al centro. */
        tcx = s_ranksTtl > 0 ? -0.40f : -0.5f; tcy = 0.0f;
        S = 1.7f;
    }
    a = b->haveFit ? 0.25f : 1.0f; /* suavizado para que no tiemble */
    b->S  += (S - b->S) * a;
    b->Tx += ((tcx - S * cx) - b->Tx) * a;
    b->Ty += ((tcy - S * cy) - b->Ty) * a;
    b->haveFit = true;
}

static void set_post_matrix(void);
static void c3d_zoom_hook(int cy, int z10) {
    if (!s_inFrame) return;
    if (cy & 0x10000) { s_zoomCx = (float)(cy & 0xFFFF); return; }  /* marca 0x3D59 */
    s_zoom = (z10 > 10 && z10 <= 40) ? z10 / 10.0f : 1.0f;
    s_zoomCy = (float)cy;
    if (s_zoom == 1.0f) s_zoomCx = 160.0f;
    set_post_matrix();
}

static void c3d_screen_hook(int code) {
    int bottom, sec;
    if (!s_inFrame || s_targetBot == NULL) return;
    sec = (code == 3) ? SEC_MINIMAP : (code == 5) ? SEC_WEAPON :
          (code == 7) ? SEC_PANEL : (code == 9) ? SEC_BALLOON :
          (code == 11) ? SEC_BALNUM : (code == 13) ? SEC_STATUS :
          (code == 15) ? SEC_RANKS : SEC_NONE;
    bottom = code != 0;
    s_botFull = (code == 0x21);
    s_zoom = 1.0f;
    s_zoomCx = 160.0f;
    if (code == 0x21) s_netuiGame = true;
    if (s_curSec != SEC_NONE && sec != s_curSec) {
        section_fit(s_curSec);
    }
    s_curSec = sec;
    if (bottom == s_screen) {
        set_post_matrix();
        return;
    }
    s_screen = bottom;
    if (bottom) {
        C3D_FrameDrawOn(s_targetBot);
        C3D_SetViewport(0, 0, 240, 320);
    } else {
        C3D_FrameDrawOn(s_target);
        C3D_SetViewport(0, 0, TOP_H, TOP_W);
    }
    set_post_matrix();
    apply_scissor();
}

static void set_post_matrix(void) {
    /* Filas de la matriz "post" (ver dkr.v.pica), sobre coordenadas de
     * recorte (x, y, z, w):
     *   1. viewport:  X' = sx*x + bx*w     Y' = sy*y + by*w
     *   2. giro de 90 grados para la pantalla de la consola:
     *        salida.x =  Y'     salida.y = -X'
     *   3. Z de OpenGL [-w, w] -> Z de la PICA [0, -w]:  z' = -0.5 z - 0.5 w
     * FVec4_New(x, y, z, w) ya ordena los componentes como espera la PICA. */
    C3D_FVec *u = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, s_uLocPost, 4);
    const float ys = (s_screen == 1 && !s_botFull) ? BOT_Y_SCALE : 1.0f;
    float S = 1.0f, Tx = 0.0f, Ty = 0.0f;
    if (s_screen == 1 && s_curSec > SEC_NONE && s_sec[s_curSec].haveFit) {
        S = s_sec[s_curSec].S;
        Tx = s_sec[s_curSec].Tx;
        Ty = s_sec[s_curSec].Ty;
    }
    if (s_screen == 1 && s_zoom != 1.0f) {
        /* 19/12: ampliar alrededor del centro en X y de la fila s_zoomCy. */
        const float yc = 1.0f - s_zoomCy / 120.0f;
        const float xc = s_zoomCx / 160.0f - 1.0f;
        S *= s_zoom;
        Tx = Tx * s_zoom + (1.0f - s_zoom) * xc;
        Ty = Ty * s_zoom + (1.0f - s_zoom) * yc;
    }
    u[0] = FVec4_New(0.0f, s_vpSy * S * ys, 0.0f, (s_vpBy * S + Ty) * ys);
    u[1] = FVec4_New(-s_vpSx * S, 0.0f, 0.0f, -(s_vpBx * S + Tx));
    u[2] = FVec4_New(0.0f, 0.0f, -0.5f, -0.5f);
    u[3] = FVec4_New(0.0f, 0.0f, 0.0f, 1.0f);
}

static bool c3d_init(void) {
    C3D_AttrInfo *attr;
    C3D_BufInfo *buf;

    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 4)) {
        printf("[C3D] C3D_Init falló\n");
        return false;
    }
    s_target = C3D_RenderTargetCreate(TOP_H, TOP_W, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    if (s_target == NULL) {
        printf("[C3D] no se pudo crear el render target\n");
        return false;
    }
    C3D_RenderTargetSetOutput(s_target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

    s_dvlb = DVLB_ParseFile((u32 *)dkr_shbin, dkr_shbin_size);
    if (s_dvlb == NULL) {
        printf("[C3D] shader no válido\n");
        return false;
    }
    shaderProgramInit(&s_program);
    shaderProgramSetVsh(&s_program, &s_dvlb->DVLE[0]);
    C3D_BindProgram(&s_program);
    s_uLocPost = shaderInstanceGetUniformLocation(s_program.vertexShader, "post");
    /* Segundo programa (vértices por GPU), si el .shbin lo trae. El primero
     * sigue siendo el de siempre: con el modo apagado nada cambia. */
    if (s_dvlb->numDVLE >= 2) {
        shaderProgramInit(&s_programGpu);
        shaderProgramSetVsh(&s_programGpu, &s_dvlb->DVLE[1]);
        s_uLocMvp  = shaderInstanceGetUniformLocation(s_programGpu.vertexShader, "mvp");
        s_uLocUvA  = shaderInstanceGetUniformLocation(s_programGpu.vertexShader, "uvA");
        s_uLocUvB  = shaderInstanceGetUniformLocation(s_programGpu.vertexShader, "uvB");
        s_uLocMisc = shaderInstanceGetUniformLocation(s_programGpu.vertexShader, "misc");
        if (shaderInstanceGetUniformLocation(s_programGpu.vertexShader, "post") != s_uLocPost)
            s_uLocMvp = -1; /* "post" debe estar en el mismo sitio en los dos */
    }

    attr = C3D_GetAttrInfo();
    AttrInfo_Init(attr);
    AttrInfo_AddLoader(attr, 0, GPU_FLOAT, 4); /* posición */
    AttrInfo_AddLoader(attr, 1, GPU_FLOAT, 4); /* color */
    AttrInfo_AddLoader(attr, 2, GPU_FLOAT, 2); /* uv0 */
    AttrInfo_AddLoader(attr, 3, GPU_FLOAT, 2); /* uv1 */
    s_attrCpu = *attr;
    /* Formato compacto (vértices por GPU): pos int16 x4, color u8 x4,
     * u/v int16 x2; la entrada v3 (uv1) queda fija a 0 (no se usa). */
    AttrInfo_Init(&s_attrGpu);
    AttrInfo_AddLoader(&s_attrGpu, 0, GPU_SHORT, 4);
    AttrInfo_AddLoader(&s_attrGpu, 1, GPU_UNSIGNED_BYTE, 4);
    AttrInfo_AddLoader(&s_attrGpu, 2, GPU_SHORT, 2);
    AttrInfo_AddFixed(&s_attrGpu, 3);

    s_vbo = (float *)linearAlloc(sizeof(float) * VTX_FLOATS * VBO_MAX_VERTS);
    if (s_vbo == NULL) {
        printf("[C3D] linearAlloc del búfer de vértices falló\n");
        return false;
    }
    buf = C3D_GetBufInfo();
    BufInfo_Init(buf);
    BufInfo_Add(buf, s_vbo, sizeof(float) * VTX_FLOATS, 4, 0x3210);
    s_bufCpu = *buf;

    s_vbo2 = (int16_t *)linearAlloc(16u * VBO2_MAX_VERTS);
    g_c3dGpuVtxOk = 0;
    if (s_vbo2 != NULL && s_uLocMvp >= 0 && s_uLocUvA >= 0 && s_uLocUvB >= 0 &&
        s_uLocMisc >= 0) {
        BufInfo_Init(&s_bufGpu);
        if (BufInfo_Add(&s_bufGpu, s_vbo2, 16, 3, 0x210) >= 0) g_c3dGpuVtxOk = 1;
    }
    if (!g_c3dGpuVtxOk) printf("[C3D] vertices por GPU no disponibles\n");
    s_vsMode = -1;
    vs_cpu_mode();

    s_tevc = (TevCacheEntry *)calloc(TEVC_SIZE, sizeof(TevCacheEntry));

    if (g_p3dsBottomHud) {
        /* La consola de texto dejó la pantalla inferior en RGB565 y con un
         * solo búfer; citro3d necesita el formato normal y doble búfer. */
        gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
        gfxSetDoubleBuffering(GFX_BOTTOM, true);
        s_targetBot = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
        if (s_targetBot != NULL && make_cloud_background()) {
            C3D_RenderTargetSetOutput(s_targetBot, GFX_BOTTOM, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
            s_bgReady = true;
            g_dkr3dsScreenHook = c3d_screen_hook;
            g_dkr3dsZoomHook = c3d_zoom_hook;
        } else {
            if (s_targetBot) { C3D_RenderTargetDelete(s_targetBot); s_targetBot = NULL; }
            printf("[C3D] no se pudo preparar la pantalla inferior\n");
        }
    }
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthMap(true, -1.0f, 0.0f);
    s_ready = true;
    printf("[C3D] renderer listo (400x240)\n");
    return true;
}

static void c3d_on_resize(void) { }

static bool c3d_start_frame(void) {
    if (!s_ready) return false;
    if (s_inFrame) {
        /* El frame anterior no llegó a cerrarse: cerrarlo para no bloquear. */
        C3D_FrameEnd(0);
        s_inFrame = false;
    }
    {
        uint64_t t0 = svcGetSystemTick();
        /*
         * Sin C3D_FRAME_SYNCDRAW: esa opción espera SIEMPRE al siguiente
         * refresco de pantalla (0-16,7 ms, ~8 de media; medido como "gpu"),
         * aunque el ritmo de 30 fps ya lo marca platform_3ds.c. Se sigue
         * esperando a que la GPU termine la imagen anterior, y el cambio de
         * búfer de pantalla lo aplica la consola en el refresco.
         */
        if (!C3D_FrameBegin(0)) return false;
        s_tFrameStart = svcGetSystemTick();
        g_c3dTicksBegin += s_tFrameStart - t0;
        g_c3dFrames++;
    }
    s_inFrame = true;
    {   /* diagnóstico de arranque (14/12): las 3 primeras imágenes */
        static int s_dbgFrames;
        if (s_dbgFrames < 3) { s_dbgFrames++; printf("[C3D] imagen %d: empieza\n", s_dbgFrames); }
    }
    s_vboUsed = 0;
    s_vbo2Used = 0;
    c3d_shadow_reset();
    s_tevCacheValid = false;
    c3dc_frame_start();
    s_screen = 0;
    s_curSec = SEC_NONE;
    s_botFull = false;     /* 19/12 */
    s_zoom = 1.0f;
    s_zoomCx = 160.0f;
    s_netuiGame = false;
    C3D_RenderTargetClear(s_target, C3D_CLEAR_ALL, 0x000000FF, 0x00FFFFFF);
    if (s_bgReady) {
        C3D_RenderTargetClear(s_targetBot, C3D_CLEAR_ALL, 0x000000FF, 0x00FFFFFF);
        draw_bottom_background();
    }
    C3D_FrameDrawOn(s_target);
    C3D_BindProgram(&s_program);
    s_vsMode = -1;
    vs_cpu_mode();
    set_post_matrix();
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthMap(true, -1.0f, 0.0f);
    /* C3D_FrameDrawOn deja el viewport a pantalla completa, pero el frontend
     * solo reenvía viewport/recorte cuando cambian: se reaplica lo último que
     * mandó para que ambos coincidan. */
    C3D_SetViewport(0, 0, TOP_H, TOP_W);
    apply_viewport();   /* reaplica el último viewport en la matriz post */
    apply_scissor();
    return true;
}

/* ===== Contador de fps en la pantalla inferior ============================
 * Arriba a la derecha: fps de los últimos 0,5 s (grande; verde >= 29,
 * amarillo >= 20, rojo menos) y, debajo, la imagen más lenta de ese rato en
 * ms. Tocar la pantalla inferior lo oculta/muestra (platform_3ds.c). */
int g_p3dsShowFps = 0; /* contador de fps apagado (v0.90); modo técnico lo enciende */
static const uint16_t k_digit3x5[10] = {
    0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF
};
static void fps_quad(float *o, float px, float py, float pw, float ph,
                     float r, float g, float b) {
    /* Píxeles de la pantalla inferior (320x240, origen arriba a la izquierda). */
    float x0 = px / 160.0f - 1.0f, x1 = (px + pw) / 160.0f - 1.0f;
    float y0 = 1.0f - py / 120.0f, y1 = 1.0f - (py + ph) / 120.0f;
    int i;
    put_vtx(o + 0 * VTX_FLOATS, x0, y0, 0, 0);
    put_vtx(o + 1 * VTX_FLOATS, x0, y1, 0, 0);
    put_vtx(o + 2 * VTX_FLOATS, x1, y1, 0, 0);
    put_vtx(o + 3 * VTX_FLOATS, x0, y0, 0, 0);
    put_vtx(o + 4 * VTX_FLOATS, x1, y1, 0, 0);
    put_vtx(o + 5 * VTX_FLOATS, x1, y0, 0, 0);
    for (i = 0; i < 6; i++) {
        float *v = o + i * VTX_FLOATS;
        v[4] = r; v[5] = g; v[6] = b; v[7] = 1.0f;
    }
}
/* Dibuja un número; devuelve los vértices usados. */
static int fps_number(float *o, int value, int digits, float x, float y, float blk,
                      float r, float g, float b) {
    int n = 0, d, row, col;
    char buf[8];
    if (value < 0) value = 0;
    for (d = digits - 1; d >= 0; d--) { buf[d] = (char)(value % 10); value /= 10; }
    for (d = 0; d < digits; d++) {
        uint16_t bits = k_digit3x5[(int)buf[d]];
        for (row = 0; row < 5; row++) {
            for (col = 0; col < 3; col++) {
                if (bits & (1u << (14 - (row * 3 + col)))) {
                    fps_quad(o + n * VTX_FLOATS, x + (d * 4 + col) * blk,
                             y + row * blk, blk, blk, r, g, b);
                    n += 6;
                }
            }
        }
    }
    return n;
}
static void draw_fps_overlay(void) {
    static uint64_t lastTick, winStart;
    static uint32_t winFrames;
    static uint64_t winWorst;
    static int shownFps = 0, shownWorst = 0;
    uint64_t now = svcGetSystemTick();
    C3D_TexEnv *env;
    float *o;
    int n = 0, i;
    if (lastTick != 0) {
        uint64_t dt = now - lastTick;
        if (dt > winWorst) winWorst = dt;
        winFrames++;
    } else {
        winStart = now;
    }
    lastTick = now;
    if (now - winStart >= (uint64_t)SYSCLOCK_ARM11 / 2 && winFrames > 0) {
        double sec = (double)(now - winStart) / (double)SYSCLOCK_ARM11;
        shownFps = (int)(winFrames / sec + 0.5);
        shownWorst = (int)((double)winWorst * 1000.0 / (double)SYSCLOCK_ARM11 + 0.5);
        winStart = now; winFrames = 0; winWorst = 0;
    }
    if (!g_p3dsShowFps || s_targetBot == NULL || !s_bgReady) return;
    if (s_vboUsed + 600 > VBO_MAX_VERTS) return;

    vs_cpu_mode();
    c3d_fog_off();
    C3D_FrameDrawOn(s_targetBot);
    C3D_SetViewport(0, 0, 240, 320);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    {
        C3D_FVec *u = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, s_uLocPost, 4);
        u[0] = FVec4_New(0.0f, 1.0f, 0.0f, 0.0f);
        u[1] = FVec4_New(-1.0f, 0.0f, 0.0f, 0.0f);
        u[2] = FVec4_New(0.0f, 0.0f, -0.5f, -0.5f);
        u[3] = FVec4_New(0.0f, 0.0f, 0.0f, 1.0f);
    }
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    for (i = 1; i < 6; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));

    o = s_vbo + (size_t)s_vboUsed * VTX_FLOATS;
    {
        float r = 0.2f, g = 1.0f, b = 0.2f;
        if (shownFps < 20) { r = 1.0f; g = 0.25f; b = 0.25f; }
        else if (shownFps < 29) { r = 1.0f; g = 0.9f; b = 0.2f; }
        /* Fondo oscuro para que se lea sobre el cielo. */
        /* Solo los fps, un poco más pequeños (antes también la peor imagen). */
        (void)shownWorst;
        fps_quad(o, 268.0f, 4.0f, 48.0f, 33.0f, 0.0f, 0.0f, 0.15f);
        n += 6;
        n += fps_number(o + n * VTX_FLOATS, shownFps > 99 ? 99 : shownFps, 2,
                        275.0f, 8.0f, 5.0f, r, g, b);
    }
    C3D_DrawArrays(GPU_TRIANGLES, s_vboUsed, n);
    s_vboUsed += n;
    s_tevCacheValid = false;
    c3d_shadow_reset();
}


/* ======================================================================== */
/*  Botón y ventana del multijugador inalámbrico (pantalla de abajo)        */
/* ======================================================================== */
#include "../3ds/netui_3ds.h"

/* Letra propia de 5x7 píxeles (mayúsculas, números y signos básicos). */
typedef struct { char c; uint8_t row[7]; } NetGlyph;
static const NetGlyph k_netFont[] = {
    { '!', { 0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04 } },
    { '\'', { 0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00 } }, /* 15/12: "HOST'S ROOM" */
    { '-', { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 } },
    { '.', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C } },
    { '/', { 0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10 } },
    { '0', { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E } },
    { '1', { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { '2', { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F } },
    { '3', { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E } },
    { '4', { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 } },
    { '5', { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E } },
    { '6', { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E } },
    { '7', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
    { '8', { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E } },
    { '9', { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C } },
    { ':', { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 } },
    { '?', { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04 } },
    { 'A', { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'B', { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E } },
    { 'C', { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E } },
    { 'D', { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E } },
    { 'E', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F } },
    { 'F', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 } },
    { 'G', { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F } },
    { 'H', { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'I', { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { 'J', { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C } },
    { 'K', { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 } },
    { 'L', { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F } },
    { 'M', { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 } },
    { 'N', { 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11 } },
    { 'O', { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'P', { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 } },
    { 'Q', { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D } },
    { 'R', { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 } },
    { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } },
    { 'T', { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } },
    { 'U', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'V', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 } },
    { 'W', { 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A } },
    { 'X', { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 } },
    { 'Y', { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 } },
    { 'Z', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F } },
};

static const uint8_t *net_glyph(char c) {
    size_t i;
    for (i = 0; i < sizeof(k_netFont) / sizeof(k_netFont[0]); i++)
        if (k_netFont[i].c == c) return k_netFont[i].row;
    return NULL;
}

static int net_text_width(const char *t, float px) {
    return (int)(strlen(t) * 6 * px - px);
}

/* Dibuja texto juntando los píxeles seguidos de cada fila en un solo
 * rectángulo (menos vértices). Devuelve vértices usados. */
static int net_text(float *o, int room, const char *t, float x, float y, float px,
                    float r, float g, float b) {
    int n = 0, row, col;
    for (; *t; t++, x += 6 * px) {
        const uint8_t *gl = net_glyph(*t);
        if (gl == NULL) continue;
        for (row = 0; row < 7; row++) {
            col = 0;
            while (col < 5) {
                int start;
                if (!(gl[row] & (0x10 >> col))) { col++; continue; }
                start = col;
                while (col < 5 && (gl[row] & (0x10 >> col))) col++;
                if (n + 6 > room) return n;
                fps_quad(o + n * VTX_FLOATS, x + start * px, y + row * px,
                         (col - start) * px, px, r, g, b);
                n += 6;
            }
        }
    }
    return n;
}

/* 15/12 RIVALS: imagen del juego (retrato) en la ventana de abajo. */
static C3D_Tex s_picTex;
static bool s_picReady;
static const unsigned char *s_picSrc;

static void draw_netui_picture(const P3dsNetUi *u) {
    C3D_TexEnv *env;
    float *o, x0, x1, y0, y1, u1, v1;
    int i;
    if (u->pic == NULL || u->picW <= 0 || u->picH <= 0 || u->picW > 64 || u->picH > 64) return;
    if (s_vboUsed + 6 > VBO_MAX_VERTS) return;
    if (!s_picReady) {
        if (!C3D_TexInit(&s_picTex, 64, 64, GPU_RGBA8)) return;
        C3D_TexSetFilter(&s_picTex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&s_picTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        s_picReady = true;
        s_picSrc = NULL;
    }
    if (s_picSrc != u->pic) {
        /* Sin reescalar: la imagen va arriba a la izquierda de la textura. */
        static uint8_t buf[64 * 64 * 4];
        int y;
        memset(buf, 0, sizeof(buf));
        for (y = 0; y < u->picH; y++)
            memcpy(buf + (size_t)y * 64 * 4, u->pic + (size_t)y * u->picW * 4, (size_t)u->picW * 4);
        write_rgba_to_tex((u8 *)s_picTex.data, buf, 64, 64, 64, 64);
        GSPGPU_FlushDataCache(s_picTex.data, s_picTex.size);
        s_picSrc = u->pic;
    }
    env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_TEXTURE0, GPU_TEXTURE0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    for (i = 1; i < 6; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
    C3D_TexBind(0, &s_picTex);
    x0 = u->picX / 160.0f - 1.0f; x1 = (u->picX + u->picDW) / 160.0f - 1.0f;
    y0 = 1.0f - u->picY / 120.0f; y1 = 1.0f - (u->picY + u->picDH) / 120.0f;
    u1 = u->picW / 64.0f; v1 = u->picH / 64.0f;
    o = s_vbo + (size_t)s_vboUsed * VTX_FLOATS;
    put_vtx(o + 0 * VTX_FLOATS, x0, y0, 0.0f, 0.0f);
    put_vtx(o + 1 * VTX_FLOATS, x0, y1, 0.0f, v1);
    put_vtx(o + 2 * VTX_FLOATS, x1, y1, u1, v1);
    put_vtx(o + 3 * VTX_FLOATS, x0, y0, 0.0f, 0.0f);
    put_vtx(o + 4 * VTX_FLOATS, x1, y1, u1, v1);
    put_vtx(o + 5 * VTX_FLOATS, x1, y0, u1, 0.0f);
    C3D_DrawArrays(GPU_TRIANGLES, s_vboUsed, 6);
    s_vboUsed += 6;
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    if (s_boundTex[0] && s_boundTex[0] < s_texNext && s_tex[s_boundTex[0]].loaded)
        C3D_TexBind(0, &s_tex[s_boundTex[0]].tex);
}

static void draw_netui_overlay(void) {
    const P3dsNetUi *u = &g_p3dsNetUi;
    C3D_TexEnv *env;
    float *o;
    int n = 0, i, room;
    if (!u->visible || s_targetBot == NULL || !s_bgReady) return;
    const bool gameDrawn = s_netuiGame && u->modal; /* 19/12: el juego dibujó la ventana */
    if (gameDrawn && u->pic == NULL) return;
    room = VBO_MAX_VERTS - s_vboUsed;
    if (room < 600) return;
    /* 15/12 RIVALS: las tarjetas tienen mucho texto; con 12000 vértices
     * se cortaban los últimos botones (VOLVER no aparecía). */
    if (room > 30000) room = 30000;

    vs_cpu_mode();
    c3d_fog_off();
    C3D_FrameDrawOn(s_targetBot);
    C3D_SetViewport(0, 0, 240, 320);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    {
        C3D_FVec *uf = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, s_uLocPost, 4);
        uf[0] = FVec4_New(0.0f, 1.0f, 0.0f, 0.0f);
        uf[1] = FVec4_New(-1.0f, 0.0f, 0.0f, 0.0f);
        uf[2] = FVec4_New(0.0f, 0.0f, -0.5f, -0.5f);
        uf[3] = FVec4_New(0.0f, 0.0f, 0.0f, 1.0f);
    }
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    for (i = 1; i < 6; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));

    o = s_vbo + (size_t)s_vboUsed * VTX_FLOATS;
    if (gameDrawn) goto picture;   /* 19/12: solo falta el retrato */
    if (u->modal) {
        /* Ventana: fondo azul oscuro a pantalla completa. */
        fps_quad(o, 0.0f, 0.0f, 320.0f, 240.0f, 0.05f, 0.08f, 0.25f);
        n += 6;
    }
    /* 15/12: estilo del menú de modos del juego (GAME SELECT): la 1.a línea
     * es el título en blanco con sombra negra; las demás en amarillo claro. */
    for (i = 0; i < u->nline && n + 400 < room; i++) {
        float px = 2.0f;
        float y = 14.0f + i * 22.0f + (i > 0 ? u->lineGap : 0);   /* 19/12: lineGap */
        int w = net_text_width(u->line[i], px);
        if (w > 310) { px = 1.0f; w = net_text_width(u->line[i], px); }
        if (u->compact && i > 0) {
            /* RIVALS: tarjeta con líneas a la izquierda y más juntas. */
            float cx = 12.0f;
            px = u->lineH > 0 ? 2.0f : 1.5f;                       /* 20/12 */
            y = (u->lineTop > 0 ? (float)u->lineTop : 34.0f) + (i - 1) * (u->lineStep > 0 ? (float)u->lineStep : 13.0f);
            /* sin sombra: la mitad de vértices */
            n += net_text(o + n * VTX_FLOATS, room - n, u->line[i], cx, y,
                          px, 1.0f, 0.88f, 0.38f);
            continue;
        }
        n += net_text(o + n * VTX_FLOATS, room - n, u->line[i],
                      (320 - w) * 0.5f + 1.0f, y + 2.0f, px, 0.0f, 0.0f, 0.0f);
        if (i == 0) {
            n += net_text(o + n * VTX_FLOATS, room - n, u->line[i],
                          (320 - w) * 0.5f, y, px, 1.0f, 1.0f, 1.0f);
        } else {
            n += net_text(o + n * VTX_FLOATS, room - n, u->line[i],
                          (320 - w) * 0.5f, y, px, 1.0f, 0.88f, 0.38f);
        }
    }
    /* Botones como las tablas de madera del juego: borde marrón oscuro,
     * madera clara arriba y más oscura abajo, texto blanco con sombra. */
    for (i = 0; i < u->nbtn && n + 400 < room; i++) {
        const P3dsUiButton *b = &u->btn[i];
        float px = 2.0f;
        float tx, ty;
        int w = net_text_width(b->text, px);
        if (w > b->w - 12) { px = 1.0f; w = net_text_width(b->text, px); }
        if (i == u->sel) {   /* 19/12: el elegido con el mando, borde dorado */
            fps_quad(o + n * VTX_FLOATS, b->x, b->y, b->w, b->h, 1.0f, 0.85f, 0.2f);
        } else {
            fps_quad(o + n * VTX_FLOATS, b->x, b->y, b->w, b->h, 0.22f, 0.11f, 0.03f);
        }
        n += 6;
        fps_quad(o + n * VTX_FLOATS, b->x + 3, b->y + 3, b->w - 6, b->h - 6,
                 0.55f, 0.33f, 0.14f);
        n += 6;
        fps_quad(o + n * VTX_FLOATS, b->x + 3, b->y + 3, b->w - 6, (b->h - 6) * 0.5f,
                 0.68f, 0.44f, 0.21f);
        n += 6;
        /* vetas de la madera */
        fps_quad(o + n * VTX_FLOATS, b->x + 8, b->y + b->h * 0.30f, b->w - 16, 1.0f,
                 0.50f, 0.30f, 0.12f);
        n += 6;
        fps_quad(o + n * VTX_FLOATS, b->x + 8, b->y + b->h * 0.72f, b->w - 16, 1.0f,
                 0.44f, 0.25f, 0.10f);
        n += 6;
        tx = b->x + (b->w - w) * 0.5f;
        ty = b->y + (b->h - 7 * px) * 0.5f;
        n += net_text(o + n * VTX_FLOATS, room - n, b->text, tx + 1.0f, ty + 2.0f,
                      px, 0.0f, 0.0f, 0.0f);
        n += net_text(o + n * VTX_FLOATS, room - n, b->text, tx, ty,
                      px, 1.0f, 1.0f, 1.0f);
    }
    if (n > 0) {
        C3D_DrawArrays(GPU_TRIANGLES, s_vboUsed, n);
        s_vboUsed += n;
    }
picture:
    draw_netui_picture(u);
    s_tevCacheValid = false;
    c3d_shadow_reset();
}

static void c3d_end_frame(void) {
    if (!s_inFrame) return;
#if P3DS_LOGS
    {   /* 16/12: búfer de vértices lleno -> sdmc:/3ds/dkr/vbo.txt, como mucho
         * una línea por segundo y solo si pasa. 20/12: solo en builds LOGS=1. */
        static uint64_t lastTk;
        const uint64_t nowTk = svcGetSystemTick();
        if (s_vboUsed > s_vboPeak[0]) s_vboPeak[0] = s_vboUsed;
        if (s_vbo2Used > s_vboPeak[1]) s_vboPeak[1] = s_vbo2Used;
        if ((s_vboFullLog[0] || s_vboFullLog[1]) && nowTk - lastTk > SYSCLOCK_ARM11) {
            FILE *vf = fopen("sdmc:/3ds/dkr/vbo.txt", "a");   /* solo si se llena */
            if (vf) {
                fprintf(vf, "vbo LLENO: saltados normal=%lu compacto=%lu (max usado %d/%d y %d/%d)\n",
                        (unsigned long)s_vboFullLog[0], (unsigned long)s_vboFullLog[1],
                        s_vboPeak[0], VBO_MAX_VERTS, s_vboPeak[1], VBO2_MAX_VERTS);
                fclose(vf);
            }
            s_vboFullLog[0] = s_vboFullLog[1] = 0;
            s_vboPeak[0] = s_vboPeak[1] = 0;
            lastTk = nowTk;
        }
    }
#endif
    if (s_curSec != SEC_NONE) section_fit(s_curSec);
    s_curSec = SEC_NONE;
    s_screen = 0;
    draw_fps_overlay();
    draw_netui_overlay();
    if (s_vboUsed > 0) {
        GSPGPU_FlushDataCache(s_vbo, sizeof(float) * VTX_FLOATS * (size_t)s_vboUsed);
    }
    if (s_vbo2Used > 0) {
        GSPGPU_FlushDataCache(s_vbo2, 16u * (size_t)s_vbo2Used);
    }
    {
        static int s_dbgEnd;
        uint64_t t0 = svcGetSystemTick();
        if (s_dbgEnd < 3) printf("[C3D] imagen %d: %d+%d vertices, enviando\n", s_dbgEnd + 1, s_vboUsed, s_vbo2Used);
        g_c3dTicksRender += t0 - s_tFrameStart;
        C3D_FrameEnd(0);
        g_c3dTicksEnd += svcGetSystemTick() - t0;
        if (s_dbgEnd < 3) { s_dbgEnd++; printf("[C3D] imagen %d: enviada\n", s_dbgEnd); }
    }
    s_inFrame = false;
}

static void c3d_finish_render(void) { }

static void c3d_shutdown(void) {
    uint32_t i;
    if (s_inFrame) { C3D_FrameEnd(0); s_inFrame = false; }
    for (i = 1; i < s_texNext; i++) {
        if (s_tex[i].loaded) C3D_TexDelete(&s_tex[i].tex);
    }
    free(s_tex);
    s_tex = NULL;
    s_texCap = 0;
    s_texNext = 1;
    while (s_shaderList) {
        struct ShaderProgram *n = s_shaderList->next;
        free(s_shaderList);
        s_shaderList = n;
    }
    if (s_vbo) { linearFree(s_vbo); s_vbo = NULL; }
    if (s_ready) {
        shaderProgramFree(&s_program);
        DVLB_Free(s_dvlb);
        C3D_RenderTargetDelete(s_target);
        if (s_targetBot) { C3D_RenderTargetDelete(s_targetBot); s_targetBot = NULL; }
        if (s_bgReady) { C3D_TexDelete(&s_bgTex); s_bgReady = false; }
        g_dkr3dsScreenHook = NULL;
        g_dkr3dsZoomHook = NULL;
        C3D_Fini();
        s_ready = false;
    }
}

/* El frontend pregunta el tamaño máximo de render fuera de pantalla. */
int gfx_opengl_max_offscreen_dim(void) { return 1024; }

struct GfxRenderingAPI gfx_citro3d_api = {
    .z_is_from_0_to_1 = c3d_z_is_from_0_to_1,
    .unload_shader = c3d_unload_shader,
    .load_shader = c3d_load_shader,
    .create_and_load_new_shader = c3d_create_and_load_new_shader,
    .lookup_shader = c3d_lookup_shader,
    .shader_get_info = c3d_shader_get_info,
    .new_texture = c3d_new_texture,
    .delete_texture = c3d_delete_texture,
    .select_texture = c3d_select_texture,
    .upload_texture = c3d_upload_texture,
    .set_sampler_parameters = c3d_set_sampler_parameters,
    .set_depth_mode = c3d_set_depth_mode,
    .set_viewport = c3d_set_viewport,
    .set_scissor = c3d_set_scissor,
    .set_blend_mode = c3d_set_blend_mode,
    .draw_triangles = c3d_draw_triangles,
    .init = c3d_init,
    .on_resize = c3d_on_resize,
    .start_frame = c3d_start_frame,
    .end_frame = c3d_end_frame,
    .finish_render = c3d_finish_render,
    .shutdown = c3d_shutdown,
};

#endif /* __3DS__ */
