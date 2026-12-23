/*
 * Botón y ventana del multijugador inalámbrico en la pantalla de abajo.
 * La lógica está en net_match_3ds.c y el dibujo en gfx_citro3d.c.
 * Coordenadas de la pantalla de abajo: 320 x 240, (0,0) arriba a la izquierda
 * (las mismas que da la pantalla táctil).
 */
#ifndef P3DS_NETUI_H
#define P3DS_NETUI_H

#define P3DS_NETUI_MAX_BTN  14  /* 15/12 online: teclado de cifras (13 botones) */
#define P3DS_NETUI_MAX_LINE 9   /* 15/12 sala: título + 4 jugadores + aviso; RIVALS: tarjeta */

typedef struct {
    short x, y, w, h;
    char text[24];
} P3dsUiButton;

typedef struct {
    int visible;     /* 1 = dibujar algo */
    int modal;       /* 1 = ventana abierta: el menú del juego no recibe botones */
    int nbtn;
    P3dsUiButton btn[P3DS_NETUI_MAX_BTN];
    int nline;
    char line[P3DS_NETUI_MAX_LINE][36];
    /* RIVALS: 1 = las líneas van a la izquierda y más juntas (tarjeta). */
    int compact;
    /* RIVALS: imagen RGBA del juego (retrato del corredor), NULL = nada.
     * picW x picH píxeles; se dibuja en (picX, picY) con tamaño picDW x picDH. */
    const unsigned char *pic;
    short picW, picH, picX, picY, picDW, picDH;
    /* 19/12: botón elegido con la cruceta/analógico (-1 = ninguno) y píxeles
     * extra entre el título y las demás líneas. */
    int sel;
    short lineGap;
    /* 20/12: tarjeta RIVALS con letra más grande: separación entre líneas
     * y alto de letra en px (0 = lo normal: 13 y 12). */
    short lineStep, lineH;
    /* 20/12 RIVALS: y de la 2.a línea de la tarjeta (0 = 34) y 1 = el
     * título nunca con la letra grande (no tiene números: un nombre con
     * cifras salía con otra letra). */
    short lineTop, titleFun;
    /* 20/12 RIVALS: 1 = título con la letra amarilla grande; lo que esa letra
     * no tiene (números, signos) va con la mediana teñida de amarillo. */
    short titleBig;
} P3dsNetUi;

extern P3dsNetUi g_p3dsNetUi;

/* platform_3ds.c, una vez por imagen. Devuelve 1 si el toque era para la
 * ventana de red (no debe hacer otra cosa, como mostrar/ocultar los fps). */
int p3ds_netui_input(int touchDown, int tx, int ty);

/* thread3_main.c (mode_menu): 1 = hay que pasar ya a la carrera en red. */
int p3ds_net_take_start(void);

/* thread3_main.c (mode_menu) pone 1 en cada imagen del menú de selección de
 * juego: solo ahí se ofrece el botón. */
extern int g_p3dsNetMenuHere;

#endif
