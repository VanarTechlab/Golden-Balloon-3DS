/*
 * Botón y ventana del multijugador inalámbrico en la pantalla de abajo.
 * La lógica está en net_match_3ds.c y el dibujo en gfx_citro3d.c.
 * Coordenadas de la pantalla de abajo: 320 x 240, (0,0) arriba a la izquierda
 * (las mismas que da la pantalla táctil).
 */
#ifndef P3DS_NETUI_H
#define P3DS_NETUI_H

#define P3DS_NETUI_MAX_BTN  3
#define P3DS_NETUI_MAX_LINE 3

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
