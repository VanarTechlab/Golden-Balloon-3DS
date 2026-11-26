/*
 * Sustitutos pequeños para el port de 3DS.
 *
 *  - gfx_character_text.c usa HarfBuzz + SheenBidi para nombres de personajes
 *    personalizados en árabe/hebreo. En 3DS no hay personajes personalizados,
 *    así que se declara "no disponible" y el juego usa su texto normal.
 *  - Variables globales que en PC define main_pc.c.
 */
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "fast3d/gfx_character_text.h"
#include "app/engine_entry.h"

MdkrCharacterPreviewResult *g_mdkrCharacterPreviewResult = NULL;
MdkrCharacterMotionReviewResult *g_mdkrCharacterMotionReviewResult = NULL;

static void stub_text_metrics(GfxCharacterTextMetrics *metrics) {
    if (metrics) {
        memset(metrics, 0, sizeof(*metrics));
        metrics->fallback_reason = GFX_CHARACTER_TEXT_FALLBACK_FONT_UNAVAILABLE;
    }
}

bool gfx_character_text_measure(const char *source, size_t source_capacity,
                                uint32_t max_width, uint32_t height,
                                GfxCharacterTextMetrics *metrics) {
    (void)source; (void)source_capacity; (void)max_width; (void)height;
    stub_text_metrics(metrics);
    return false;
}

bool gfx_character_text_render_rgba(
    const char *source, size_t source_capacity, uint32_t max_width,
    uint32_t height, uint8_t *output, size_t output_size,
    size_t output_stride, GfxCharacterTextMetrics *metrics) {
    (void)source; (void)source_capacity; (void)max_width; (void)height;
    (void)output; (void)output_size; (void)output_stride;
    stub_text_metrics(metrics);
    return false;
}

const char *gfx_character_text_fallback_reason_name(
    GfxCharacterTextFallbackReason reason) {
    (void)reason;
    return "font-unavailable";
}

const char *gfx_character_text_latin_face_base85(void)  { return ""; }
const char *gfx_character_text_arabic_face_base85(void) { return ""; }
const char *gfx_character_text_hebrew_face_base85(void) { return ""; }
void gfx_character_text_shutdown(void) { }

/* ======================================================================== *
 * Funciones POSIX que usan algunos archivos de platform/ (rutas de usuario,
 * mods) y que la libc de devkitARM puede no traer. Son "débiles": si la libc
 * ya las tiene, el enlazador usa las de la libc.
 * ======================================================================== */
#ifdef __3DS__
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef AT_FDCWD
#define AT_FDCWD -100
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x100
#endif

#define P3DS_WEAK __attribute__((weak))

P3DS_WEAK int openat(int fd, const char *path, int flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    if (fd == AT_FDCWD || (path != NULL && (path[0] == '/' || strchr(path, ':') != NULL))) {
        return open(path, flags, mode);
    }
    errno = ENOSYS;
    return -1;
}

P3DS_WEAK int fstatat(int fd, const char *path, struct stat *st, int flags) {
    (void)flags;
    if (fd == AT_FDCWD || (path != NULL && (path[0] == '/' || strchr(path, ':') != NULL))) {
        return stat(path, st);
    }
    errno = ENOSYS;
    return -1;
}

P3DS_WEAK DIR *fdopendir(int fd) {
    (void)fd;
    errno = ENOSYS;
    return NULL;
}

#ifndef dirfd
P3DS_WEAK int dirfd(DIR *dir) {
    (void)dir;
    errno = ENOSYS;
    return -1;
}
#endif

P3DS_WEAK int link(const char *existing, const char *newpath) {
    (void)existing; (void)newpath;
    errno = EPERM;
    return -1;
}

P3DS_WEAK int kill(pid_t pid, int sig) {
    (void)pid; (void)sig;
    errno = ESRCH;
    return -1;
}

P3DS_WEAK pid_t getpid(void) { return 1; }

/* newlib de devkitARM no trae posix_memalign; sí trae memalign. */
extern void *memalign(size_t alignment, size_t size);
P3DS_WEAK int posix_memalign(void **out, size_t alignment, size_t size) {
    void *p;
    if (out == NULL) return EINVAL;
    if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0) return EINVAL;
    p = memalign(alignment, size);
    if (p == NULL) return ENOMEM;
    *out = p;
    return 0;
}

P3DS_WEAK int execvp(const char *file, char *const argv[]) {
    (void)file; (void)argv;
    errno = ENOSYS;
    return -1;
}
#endif /* __3DS__ */
