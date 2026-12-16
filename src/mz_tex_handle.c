/*
 * mz_tex_handle.c - see mz_tex_handle.h.
 *
 * Open-addressed table keyed by guest texture VA.  Pure bookkeeping: stores
 * VAs and metadata, never touches guest memory and never frees anything.
 */
#include "mz_tex_handle.h"
#include <string.h>

/* Three states are required with open addressing + deletion: an erased slot
 * must be a tombstone, not "empty", or it truncates the probe chain for every
 * later key that hashed past it. */
#define SLOT_EMPTY 0u
#define SLOT_USED  1u
#define SLOT_TOMB  2u

typedef struct {
    mz_tex_entry_t e;
    uint8_t        state;
} slot_t;

static slot_t g_tab[MZ_TEX_TABLE_CAP];
static uint32_t g_next_id = 1;
static uint32_t g_entries, g_collisions;

/* Mix a 32-bit key (guest VAs here are highly structured -> need mixing). */
static uint32_t mix32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static uint32_t slot_of(uint32_t key) {
    return mix32(key) & (MZ_TEX_TABLE_CAP - 1);
}

static mz_tex_entry_t *find_slot(uint32_t guest_va) {
    if (!guest_va) return NULL;
    uint32_t i = slot_of(guest_va);
    for (uint32_t n = 0; n < MZ_TEX_TABLE_CAP; n++) {
        slot_t *s = &g_tab[(i + n) & (MZ_TEX_TABLE_CAP - 1)];
        if (s->state == SLOT_EMPTY) return NULL;   /* tombstone != end of chain */
        if (s->state == SLOT_USED && s->e.guest_va == guest_va) return &s->e;
    }
    return NULL;
}

void mz_tex_table_reset(void) {
    memset(g_tab, 0, sizeof g_tab);
    g_next_id = 1;
    g_entries = g_collisions = 0;
}

uint32_t mz_tex_register(uint32_t guest_va, uint32_t pixel_va,
                         uint32_t w, uint32_t h, uint32_t pitch,
                         uint32_t bpp, uint32_t fmt) {
    if (!guest_va) return 0;
    mz_tex_entry_t *e = find_slot(guest_va);
    if (e) {
        /* Same id always; bump revision only on a real content/dim change. */
        if (e->pixel_va != pixel_va || e->w != w || e->h != h ||
            e->pitch != pitch || e->bpp != bpp || e->fmt != fmt) {
            e->pixel_va = pixel_va; e->w = w; e->h = h;
            e->pitch = pitch; e->bpp = bpp; e->fmt = fmt;
            e->revision++;
        }
        return e->id;
    }
    /* Insert into the first free slot.  Reuse a tombstone if we saw one, but
     * keep probing to the first EMPTY slot so a duplicate key further along
     * the chain cannot be missed (we already ruled one out via find_slot). */
    uint32_t i = slot_of(guest_va);
    int32_t tomb = -1;
    uint32_t probe = 0;
    for (; probe < MZ_TEX_TABLE_CAP; probe++) {
        slot_t *s = &g_tab[(i + probe) & (MZ_TEX_TABLE_CAP - 1)];
        if (s->state == SLOT_EMPTY) {
            slot_t *dst = (tomb >= 0) ? &g_tab[tomb & (MZ_TEX_TABLE_CAP - 1)] : s;
            dst->state = SLOT_USED;
            memset(&dst->e, 0, sizeof dst->e);
            dst->e.id = g_next_id++;
            dst->e.guest_va = guest_va;
            dst->e.pixel_va = pixel_va;
            dst->e.w = w; dst->e.h = h; dst->e.pitch = pitch;
            dst->e.bpp = bpp; dst->e.fmt = fmt;
            dst->e.revision = 1;
            g_entries++;
            if (probe) g_collisions += probe;
            return dst->e.id;
        }
        if (s->state == SLOT_TOMB && tomb < 0)
            tomb = (int32_t)((i + probe) & (MZ_TEX_TABLE_CAP - 1));
    }
    /* No EMPTY slot: reuse a tombstone if one was found, else table is full. */
    if (tomb >= 0) {
        slot_t *dst = &g_tab[tomb & (MZ_TEX_TABLE_CAP - 1)];
        dst->state = SLOT_USED;
        memset(&dst->e, 0, sizeof dst->e);
        dst->e.id = g_next_id++;
        dst->e.guest_va = guest_va;
        dst->e.pixel_va = pixel_va;
        dst->e.w = w; dst->e.h = h; dst->e.pitch = pitch;
        dst->e.bpp = bpp; dst->e.fmt = fmt;
        dst->e.revision = 1;
        g_entries++;
        return dst->e.id;
    }
    return 0;   /* table genuinely full (no empty and no tombstone) */
}

const mz_tex_entry_t *mz_tex_find(uint32_t guest_va) {
    return find_slot(guest_va);
}

uint32_t mz_tex_resource_id(uint32_t guest_va) {
    const mz_tex_entry_t *e = find_slot(guest_va);
    return e ? e->id : 0;
}

void mz_tex_touch(uint32_t guest_va) {
    mz_tex_entry_t *e = find_slot(guest_va);
    if (e) e->revision++;
}

void mz_tex_invalidate(uint32_t guest_va) {
    if (!guest_va) return;
    uint32_t i = slot_of(guest_va);
    for (uint32_t n = 0; n < MZ_TEX_TABLE_CAP; n++) {
        slot_t *s = &g_tab[(i + n) & (MZ_TEX_TABLE_CAP - 1)];
        if (s->state == SLOT_EMPTY) return;   /* end of chain: key not present */
        if (s->state == SLOT_USED && s->e.guest_va == guest_va) {
            /* Tombstone so later probes in this chain stay reachable. */
            s->state = SLOT_TOMB;
            memset(&s->e, 0, sizeof s->e);
            if (g_entries) g_entries--;
            return;
        }
    }
}

void mz_tex_stats(uint32_t *entries, uint32_t *max_id, uint32_t *collisions) {
    if (entries)    *entries = g_entries;
    if (max_id)     *max_id = g_next_id ? g_next_id - 1 : 0;
    if (collisions) *collisions = g_collisions;
}
