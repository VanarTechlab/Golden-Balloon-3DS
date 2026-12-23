/*
 * Países de las tarjetas de RIVALS (se muestran como siglas; las siglas
 * están en k_spCodes de rivals_3ds.c, en este mismo orden).
 * 16/12: quitados los rectángulos de las banderas (ya no se dibujan).
 */
#ifndef P3DS_FLAGS_H
#define P3DS_FLAGS_H

typedef struct { const char *name; } P3dsFlag;

static const P3dsFlag k_p3dsFlags[] = {
    { "NONE" },
    { "CHILE" },
    { "ARGENTINA" },
    { "MEXICO" },
    { "SPAIN" },
    { "USA" },
    { "JAPAN" },
    { "FRANCE" },
    { "ITALY" },
    { "GERMANY" },
    { "UK" },
    { "BRAZIL" },
    { "PERU" },
    { "COLOMBIA" },
    { "URUGUAY" },
    { "CANADA" },
    { "VENEZUELA" },
    { "BOLIVIA" },
    { "ECUADOR" },
    { "PARAGUAY" },
};
#define P3DS_NUM_FLAGS ((int)(sizeof(k_p3dsFlags) / sizeof(k_p3dsFlags[0])))

#endif
