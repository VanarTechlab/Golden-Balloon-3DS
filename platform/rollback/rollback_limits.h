/* One source of truth for the production real-game rollback budget. */
#ifndef MDKR_ROLLBACK_LIMITS_H
#define MDKR_ROLLBACK_LIMITS_H

/* A correction needs the completed boundary immediately before its first
 * replayed tick. Thirty-two snapshots therefore retain at most thirty-one
 * replayed ticks, or an input whose authored-tick age is at most thirty. */
#if defined(__3DS__)
/* 3DS (08/12): la red va por turnos (cada consola espera los botones del
 * otro, nm_take_dirty nunca pide corregir), así que el anillo casi no se usa.
 * MEDIDO en New 3DS: 32 copias x 391 KB (12,5 MB) ya no cabían en memoria y
 * la carrera en red se cerraba al empezar ("stage=snapshot-ring"). */
#define MDKR_ROLLBACK_SNAPSHOT_SLOTS 8u
#else
#define MDKR_ROLLBACK_SNAPSHOT_SLOTS 32u
#endif
#define MDKR_ROLLBACK_MAX_REPLAY_TICKS (MDKR_ROLLBACK_SNAPSHOT_SLOTS - 1u)
#define MDKR_ROLLBACK_MAX_INPUT_AGE_TICKS \
    (MDKR_ROLLBACK_MAX_REPLAY_TICKS - 1u)
/* Client-side authority memory is a product budget, not a best-effort malloc.
 * Sixteen MiB includes the fixed ModelInstance arena while still rejecting a
 * silently expanded authority surface. */
#define MDKR_ROLLBACK_MAX_RING_BYTES (16u * 1024u * 1024u)

#endif /* MDKR_ROLLBACK_LIMITS_H */
