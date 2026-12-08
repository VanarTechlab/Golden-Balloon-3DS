# Golden Balloon 3DS

**Port de Diddy Kong Racing de PC a Nintendo 3DS · por Vanar ([VanarTechlab](https://vanartechlab.pages.dev))**
*Diddy Kong Racing PC-to-Nintendo-3DS port · by Vanar*

Golden Balloon 3DS es la versión para Nintendo 3DS de
[Golden Balloon](https://github.com/akratch/goldenballoon), el port nativo de PC
de Diddy Kong Racing creado por **akratch** a partir de la
[decompilación](https://github.com/DavidSM64/Diddy-Kong-Racing) de la comunidad.

**Este repositorio no contiene la ROM ni recursos del juego original.**
Necesitas tu propia copia (ROM de tu cartucho).

## Descarga

Última versión: [Releases](https://github.com/VanarTechlab/Golden-Balloon-3DS/releases/latest)
· Página del proyecto: [vanartechlab.pages.dev/goldenballoon3ds](https://vanartechlab.pages.dev/goldenballoon3ds/)

## Qué tiene la versión de 3DS

- Las dos pantallas: el juego arriba; abajo, el mapa del circuito y el objeto en
  carrera, y el mapa y el progreso (globos, trofeos, llaves) en el modo aventura.
- Juego completo: aventura, carreras y contrarreloj con kart, aerodeslizador y avión.
- New 3DS: 804 MHz, sonido en el núcleo 2 y más distancia de dibujado (30 fps).
- Old 3DS / 2DS: optimizada en v0.9.5 (unos 20 fps estables en carrera), con
  algunos recortes (ver la tabla de abajo).
- Renderer propio con citro3d (`platform/fast3d/gfx_citro3d.c`).
- Instalable como `.cia` (icono, banner y melodía propios) o `.3dsx`.
- Multijugador inalámbrico entre 2 consolas (también New 3DS ↔ Old 3DS), en fase
  **beta**: botón táctil "MULTIJUGADOR INALAMBRICO" en el menú de Aventura / Tracks.

## Diferencias entre New 3DS y Old 3DS

El juego detecta la consola y se ajusta solo (los ajustes de Old valen para
3DS, 3DS XL y 2DS). En las consolas antiguas tiene estas diferencias:

| | New 3DS / New 2DS XL | Old 3DS / 3DS XL / 2DS |
|---|---|---|
| Velocidad | 30 fps | 20 fps estables (unos 15 con todos los karts juntos) |
| Corredores (1 jugador) | 8 | 8 |
| Corredores (multijugador) | 6 | 4 |
| Distancia de dibujado | objetos al 75 % | objetos al 40 %, escenario más corto |
| Adornos de las pistas (1 jugador) | Todos | Sin los que el juego quita en multijugador (árboles, dinosaurios, peces…) |
| Karts de la IA | Detalle normal | Modelos más simples antes |
| Selección de personaje | Con Taj, Wizpig y Terry | Sin Taj, Wizpig ni Terry |
| Eco en el sonido | Sí | No |

- En Old 3DS, en algunas pistas se nota a lo lejos que el escenario aún no está dibujado.
- Multijugador entre una New 3DS y una Old 3DS: las dos usan 4 corredores para ir
  sincronizadas, y la salida de la carrera puede ir algo más lenta.

## Novedades de v0.9.5

- **Old 3DS / 2DS mucho más rápida**: de unos 12 fps a 20 fps estables en carrera.
  - El sonido se calcula en el otro núcleo del procesador.
  - La lógica avanza un paso por imagen, como en la N64.
  - Menos detalle a lo lejos y en los karts de la IA.
- Old 3DS: vuelven los 8 corredores en 1 jugador; sin niebla.
- Old 3DS: menos chasquidos en el sonido.
- Old 3DS: arreglado el logo de Rare que desaparecía medio segundo al iniciar.
- Multijugador New 3DS ↔ Old 3DS probado en consolas reales: carrera y revancha
  sincronizadas, y la Old ya sigue el ritmo de la New durante la carrera.
- Sin modo técnico en la versión de distribución.

## Novedades de v0.90

- Primera versión pública.
- Arreglado: el sonido podía estropearse al azar en New 3DS (sonido del kart que
  desaparecía o cambiaba, música con cortes).
- Old 3DS: 6 corredores en 1 jugador, 4 en multijugador, distancia de dibujado al 42 %.
- Arranque directo (sin pantallas de prueba) y sin contador de fps.

## ROM

| ROM | ¿Funciona? |
|---|---|
| USA 1.1 (Rev 1) | Sí |
| Europa 1.1 (Rev 1) | Sí |
| USA 1.0, Europa 1.0, Japón | No |

Exactamente 12 MB, sin cabecera, formato `.z64`, `.v64` o `.n64`.
Renómbrala a `baserom.us.v80.z64` y cópiala a `sdmc:/3ds/dkr/`.

## Compilar

Necesitas devkitPro (devkitARM, libctru, citro3d) en Linux o WSL:

```
bash compilar_3ds.sh          # o: make -f Makefile.3ds && make -f Makefile.3ds cia
```

El script descarga `makerom` y `bannertool` la primera vez y deja
`Golden Balloon 3DS.cia` / `.3dsx` en `salida_3ds/`.
Opciones: `ONLINE=0` (sin multijugador), `LOGS=1` (registros de prueba en la SD).

Código propio del port de 3DS: `platform/3ds/`, `platform/fast3d/gfx_citro3d.c`,
`Makefile.3ds`, `compilar_3ds.sh` y ajustes marcados con `__3DS__` en el resto.

## Créditos

- **Vanar** — port a Nintendo 3DS.
- **akratch** — [Golden Balloon](https://github.com/akratch/goldenballoon), el port de PC en el que se basa.
- **DavidSM64** y los colaboradores de la [decompilación de Diddy Kong Racing](https://github.com/DavidSM64/Diddy-Kong-Racing).
- Los proyectos **sm64ex / fast3d**, base del sistema de dibujado.
- **Rare**, creadores de Diddy Kong Racing (1997).

El README original de Golden Balloon está en [README_GOLDEN_BALLOON.md](README_GOLDEN_BALLOON.md).

## Legal

Proyecto de fans, gratuito y no oficial. No está afiliado, respaldado ni
patrocinado por Nintendo, Rare ni ningún otro titular de derechos. Diddy Kong
Racing y todas las marcas mencionadas pertenecen a sus respectivos dueños.
Código propio bajo licencia MIT ([LICENSE](LICENSE)); ver también
[NOTICE.md](NOTICE.md) y [DISCLAIMER.md](DISCLAIMER.md).
No se distribuyen ROMs.
