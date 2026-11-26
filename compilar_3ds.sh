#!/bin/bash
# v0.90: el multijugador va integrado; ONLINE=0 solo para pruebas sin red.
export ONLINE="${ONLINE:-1}"
# Compila Golden Balloon para 3DS.
#
#  1. Copia el proyecto desde D:\Proyectos\DKR 3DS\goldenballoon a ~/dkr3ds
#     (compilar dentro de WSL es mucho más rápido y evita el espacio de la ruta).
#  2. Compila con devkitARM (Makefile.3ds).
#  3. Deja "Golden Balloon 3DS.3dsx"/.cia y compilar_3ds.log en D:\Proyectos\DKR 3DS\salida_3ds
#     y abre esa carpeta en el Explorador.
#
# Uso:   ~/compilar_dkr3ds.sh          (compilación normal)
#        ~/compilar_dkr3ds.sh limpio   (borra lo compilado y empieza de cero)

ORIGEN="/mnt/d/Proyectos/DKR 3DS/goldenballoon"
SALIDA="/mnt/d/Proyectos/DKR 3DS/salida_3ds"
COMPILAR="$HOME/dkr3ds"
LOG="$SALIDA/compilar_3ds.log"

export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
export DEVKITARM="${DEVKITARM:-$DEVKITPRO/devkitARM}"
export PATH="$DEVKITPRO/tools/bin:$DEVKITARM/bin:$PATH"

mkdir -p "$SALIDA" "$COMPILAR"

if [ ! -d "$ORIGEN" ]; then
    echo "No encuentro $ORIGEN"
    exit 1
fi

echo "==> Copiando el proyecto a $COMPILAR ..."
rsync -a --delete \
    --exclude build --exclude build-3ds --exclude .git \
    --exclude '*.3dsx' --exclude '*.cia' --exclude 'baserom*' \
    "$ORIGEN/" "$COMPILAR/"

cd "$COMPILAR" || exit 1

if [ "$1" = "limpio" ]; then
    make -f Makefile.3ds clean
fi

echo "==> Compilando (el primer build tarda unos minutos) ..."
make -f Makefile.3ds -j"$(nproc)" 2>&1 | tee "$LOG"
ESTADO=${PIPESTATUS[0]}

if [ "$ESTADO" -ne 0 ] || [ ! -f golden_balloon.3dsx ]; then
    echo
    echo "==> ERROR al compilar. Primeros errores:"
    grep -n -m 25 -E "error|undefined reference" "$LOG"
    echo
    echo "Log completo: D:\\Proyectos\\DKR 3DS\\salida_3ds\\compilar_3ds.log"
    exit 1
fi

NOMBRE="Golden Balloon 3DS"
cp golden_balloon.3dsx "$SALIDA/$NOMBRE.3dsx"
# El .elf sirve para traducir las direcciones de un crash (PC/LR) a funciones.
if [ "$ONLINE" = "1" ]; then BUILD_DIR=build-3ds-red; CIA_NOMBRE="$NOMBRE.cia"
else BUILD_DIR=build-3ds; CIA_NOMBRE="$NOMBRE (sin red).cia"; fi
cp "$BUILD_DIR/golden_balloon.elf" "$SALIDA/$NOMBRE.elf" 2>/dev/null || true

# ---- .cia instalable (FBI) ----
# makerom y bannertool no vienen con devkitPro: la primera vez se descargan
# de GitHub (3DSGuy/Project_CTR y diasurgical/bannertool) a ~/dkr3ds-herramientas.
HERR="$HOME/dkr3ds-herramientas"
mkdir -p "$HERR"
descargar() {  # url destino
    if command -v curl >/dev/null 2>&1; then curl -fsSL -o "$2" "$1"
    else wget -q -O "$2" "$1"; fi
}
descomprimir() {  # zip carpeta
    python3 -c "import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])" "$1" "$2"
}
MAKEROM_BIN="$(command -v makerom || echo "$HERR/makerom")"
if [ ! -x "$MAKEROM_BIN" ]; then
    echo "==> Descargando makerom (solo la primera vez) ..."
    descargar "https://github.com/3DSGuy/Project_CTR/releases/download/makerom-v0.19.0/makerom-v0.19.0-ubuntu_x86_64.zip" "$HERR/makerom.zip" \
        && descomprimir "$HERR/makerom.zip" "$HERR/makerom_zip" \
        && cp "$(find "$HERR/makerom_zip" -type f -name makerom | head -1)" "$HERR/makerom" \
        && chmod +x "$HERR/makerom"
    MAKEROM_BIN="$HERR/makerom"
fi
BANNERTOOL_BIN="$(command -v bannertool || echo "$HERR/bannertool")"
if [ ! -x "$BANNERTOOL_BIN" ]; then
    echo "==> Descargando bannertool (solo la primera vez) ..."
    descargar "https://github.com/diasurgical/bannertool/releases/download/1.2.0/bannertool.zip" "$HERR/bannertool.zip" \
        && descomprimir "$HERR/bannertool.zip" "$HERR/bannertool_zip" \
        && cp "$(find "$HERR/bannertool_zip" -type f -name bannertool -path '*linux*x86_64*' | head -1)" "$HERR/bannertool" \
        && chmod +x "$HERR/bannertool"
    BANNERTOOL_BIN="$HERR/bannertool"
fi

CIA_OK=0
if [ -x "$MAKEROM_BIN" ] && [ -x "$BANNERTOOL_BIN" ]; then
    echo "==> Creando el .cia ..."
    rm -f golden_balloon.cia
    if make -f Makefile.3ds cia MAKEROM="$MAKEROM_BIN" BANNERTOOL="$BANNERTOOL_BIN" 2>&1 | tee -a "$LOG" \
       && [ -f golden_balloon.cia ]; then
        cp golden_balloon.cia "$SALIDA/$CIA_NOMBRE"
        CIA_OK=1
    fi
else
    echo "==> No pude conseguir makerom/bannertool: solo se hizo el .3dsx"
fi

echo
echo "==> LISTO: D:\\Proyectos\\DKR 3DS\\salida_3ds\\$NOMBRE.3dsx"
if [ "$CIA_OK" = "1" ]; then
    echo "==> LISTO: D:\\Proyectos\\DKR 3DS\\salida_3ds\\$CIA_NOMBRE  (instalar con FBI)"
else
    echo "==> El .cia NO se pudo crear (mira el final de compilar_3ds.log)"
fi
echo "    La ROM sigue en la SD: /3ds/dkr/baserom.us.v80.z64"

if command -v explorer.exe >/dev/null 2>&1; then
    explorer.exe "$(wslpath -w "$SALIDA")" >/dev/null 2>&1 || true
fi
