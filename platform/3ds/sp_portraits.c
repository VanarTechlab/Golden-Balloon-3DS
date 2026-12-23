/*
 * RIVALS: retratos de los corredores para las tarjetas.
 *
 * No hay imágenes en el código: se cargan en tiempo de ejecución los
 * mismos retratos que el juego usa en el marcador (elemento del HUD
 * HUD_SPRITE_PORTRAIT + personaje), sacados de la ROM del jugador, y se
 * pasan a RGBA para dibujarlos en la pantalla de abajo.
 * Este archivo NO incluye 3ds.h (tipos del juego).
 */
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include "structs.h"
#include "asset_enums.h"
#include "asset_loading.h"
#include "memory.h"
#include "textures_sprites.h"
#include "game_ui.h"

#define SPP_CHARS 10
#define SPP_MAX   64

extern u8 *gCiPalettes;
extern s32 gCiPalettesSize;

static uint8_t s_pix[SPP_CHARS][SPP_MAX * SPP_MAX * 4];
static int s_pw[SPP_CHARS], s_ph[SPP_CHARS];
static signed char s_state[SPP_CHARS]; /* 0 sin intentar, 1 listo, -1 falló */

static uint8_t sc5(unsigned v) { return (uint8_t)((v << 3) | (v >> 2)); }

static void rgba16_px(uint16_t c, uint8_t *o) {
    o[0] = sc5(c >> 11); o[1] = sc5((c >> 6) & 31); o[2] = sc5((c >> 1) & 31);
    o[3] = (c & 1) ? 255 : 0;
}

/* Copia una textura del juego (cabecera + texeles) dentro del lienzo. */
static void spp_blit(TextureHeader *tex, uint8_t *canvas, int cw, int ch, int ox, int oy) {
    const int w = tex->width, h = tex->height, fmt = tex->format & 0xF;
    const uint8_t *src = (const uint8_t *)(tex + 1);
    const int interlaced = (tex->flags & 0x04) != 0;
    int x, y;
    int bpp2; /* bits por texel */
    switch (fmt) {
    case 0: bpp2 = 32; break;
    case 1: case 4: bpp2 = 16; break;
    case 2: case 5: case 8: bpp2 = 8; break;
    default: bpp2 = 4; break;
    }
    for (y = 0; y < h; y++) {
        const int rowBytes = (w * bpp2 + 7) / 8;
        const uint8_t *row = src + (size_t)y * rowBytes;
        uint8_t tmp[SPP_MAX * 4];
        if (interlaced && (y & 1) && rowBytes <= (int)sizeof(tmp)) {
            /* Filas impares: palabras de 32 bits intercambiadas (TMEM). */
            int k;
            for (k = 0; k + 8 <= rowBytes; k += 8) {
                memcpy(tmp + k, row + k + 4, 4);
                memcpy(tmp + k + 4, row + k, 4);
            }
            if (k < rowBytes) memcpy(tmp + k, row + k, (size_t)(rowBytes - k));
            row = tmp;
        }
        for (x = 0; x < w; x++) {
            uint8_t px[4] = { 0, 0, 0, 0 };
            const int dx = ox + x, dy = oy + y;
            switch (fmt) {
            case 0: memcpy(px, row + x * 4, 4); break;
            case 1: rgba16_px((uint16_t)((row[x * 2] << 8) | row[x * 2 + 1]), px); break;
            case 4: px[0] = px[1] = px[2] = row[x * 2]; px[3] = row[x * 2 + 1]; break;
            case 2: px[0] = px[1] = px[2] = px[3] = row[x]; break;
            case 5: px[0] = px[1] = px[2] = (uint8_t)((row[x] >> 4) * 17); px[3] = (uint8_t)((row[x] & 15) * 17); break;
            case 7: case 8: {
                const int idx = fmt == 8 ? row[x] : ((x & 1) ? (row[x >> 1] & 15) : (row[x >> 1] >> 4));
                const int off = tex->ciPaletteOffset + idx * 2;
                if (gCiPalettes && tex->ciPaletteOffset >= 0 && off + 1 < gCiPalettesSize)
                    rgba16_px((uint16_t)((gCiPalettes[off] << 8) | gCiPalettes[off + 1]), px);
                break;
            }
            default: {
                const int v = (x & 1) ? (row[x >> 1] & 15) : (row[x >> 1] >> 4);
                px[0] = px[1] = px[2] = px[3] = (uint8_t)(v * 17);
                break;
            }
            }
            if (dx < 0 || dy < 0 || dx >= cw || dy >= ch || px[3] == 0) continue;
            memcpy(canvas + ((size_t)dy * cw + dx) * 4, px, 4);
        }
    }
}

#ifndef P3DS_LOGS
#define P3DS_LOGS 0
#endif
static void spp_log(int c, const char *what, long a, long b, long d, long e) {
    FILE *f;
    if (!P3DS_LOGS) return;   /* 20/12: registro solo en builds LOGS=1 */
    f = fopen("sdmc:/3ds/dkr/rivales.txt", "a");
    if (!f) return;
    fprintf(f, "[retrato %d] %s %ld %ld %ld %ld\n", c, what, a, b, d, e);
    fclose(f);
}

static int spp_opaque(int c) {
    int i, n = 0;
    for (i = 0; i < s_pw[c] * s_ph[c]; i++) if (s_pix[c][i * 4 + 3]) n++;
    return n;
}

/* Carga el retrato del personaje (0..9) la primera vez. Hilo del juego. */
static void spp_load(int c) {
    s16 *ids;
    s32 id; /* sin signo: los ids de textura tienen el bit 15 puesto (0xC0xx) */
    uint8_t *out = s_pix[c];
    s_state[c] = -1;
    ids = (s16 *)asset_table_load(ASSET_HUD_ELEMENT_IDS);
    if (ids == NULL) { spp_log(c, "sin tabla HUD", 0, 0, 0, 0); return; }
    id = (u16)ids[HUD_SPRITE_PORTRAIT + c];
    mempool_free(ids);
    spp_log(c, "id (hex) / tipo", (long)(id & 0xFFFF), (long)((id >> 14) & 3), (long)HUD_SPRITE_PORTRAIT, 0);
    if (id == 0xFFFF) return;
    memset(out, 0, sizeof(s_pix[c]));
    if ((id & ASSET_MASK_TEXTURE) == ASSET_MASK_TEXTURE) {
        TextureHeader *tex = load_texture(id & 0x3FFF);
        if (tex == NULL) { spp_log(c, "textura no carga", 0, 0, 0, 0); return; }
        s_pw[c] = tex->width < SPP_MAX ? tex->width : SPP_MAX;
        s_ph[c] = tex->height < SPP_MAX ? tex->height : SPP_MAX;
        spp_blit(tex, out, s_pw[c], s_ph[c], 0, 0);
        spp_log(c, "textura ancho/alto/formato/opacos", tex->width, tex->height, tex->format, spp_opaque(c));
        tex_free(tex);
    } else if (id & ASSET_MASK_SPRITE) {
        Sprite *sp = tex_load_sprite(id & 0x3FFF, 1);
        int i, maxX = 0, maxY = 0, minX = 127, minY = 127;
        if (sp == NULL || sp->textures == NULL || sp->numberOfTextures <= 0) {
            spp_log(c, "sprite no carga", sp != NULL, sp ? sp->numberOfTextures : 0, 0, 0);
            if (sp) sprite_free(sp);
            return;
        }
        for (i = 0; i < sp->numberOfTextures; i++) {
            TextureHeader *t = sp->textures[i];
            if (!t) continue;
            if (t->posX < minX) minX = t->posX;
            if (t->posY < minY) minY = t->posY;
            if (t->posX + t->width > maxX) maxX = t->posX + t->width;
            if (t->posY + t->height > maxY) maxY = t->posY + t->height;
        }
        s_pw[c] = maxX - minX; s_ph[c] = maxY - minY;
        if (s_pw[c] <= 0 || s_ph[c] <= 0) { sprite_free(sp); return; }
        if (s_pw[c] > SPP_MAX) s_pw[c] = SPP_MAX;
        if (s_ph[c] > SPP_MAX) s_ph[c] = SPP_MAX;
        for (i = 0; i < sp->numberOfTextures; i++)
            if (sp->textures[i])
                spp_blit(sp->textures[i], out, s_pw[c], s_ph[c],
                         sp->textures[i]->posX - minX, sp->textures[i]->posY - minY);
        spp_log(c, "sprite texturas/ancho/alto/opacos", sp->numberOfTextures, s_pw[c], s_ph[c], spp_opaque(c));
        if (sp->textures[0]) spp_log(c, "  1a textura w/h/formato/flags", sp->textures[0]->width,
                                     sp->textures[0]->height, sp->textures[0]->format, sp->textures[0]->flags);
        sprite_free(sp);
    } else {
        spp_log(c, "tipo desconocido", (long)(id & 0xFFFF), 0, 0, 0);
        return;
    }
    s_state[c] = 1;
}

/* RGBA del retrato (ancho x alto, filas seguidas) o NULL si no hay. */
const unsigned char *p3ds_portrait_rgba(int character, int *w, int *h) {
    if (character < 0 || character >= SPP_CHARS) return NULL;
    if (s_state[character] == 0) spp_load(character);
    if (s_state[character] != 1) return NULL;
    *w = s_pw[character];
    *h = s_ph[character];
    return s_pix[character];
}
