/*
 * subtitle_manager.c
 *
 * Thread-safe per-track subtitle decoder manager.
 *
 * ADAPT: Replace subtitle_decoder_* and spu_Queue with your project's real symbols.
 */

#include "subtitle_manager.h"
#include <vlc_common.h>
#include <vlc_threads.h> /* for vlc_mutex_t / vlc_mutex_* */
#include <stdlib.h>
#include <string.h>

/* --- ADAPT: replace these with your actual decoder API --- */
typedef struct subtitle_decoder_t subtitle_decoder_t;
subtitle_decoder_t *subtitle_decoder_Create(const es_format_t *fmt);
void subtitle_decoder_Destroy(subtitle_decoder_t *d);
subpicture_t *subtitle_decoder_Decode(subtitle_decoder_t *d, block_t *pkt);
/* --- end ADAPT --- */

/* ADAPT: spu_Queue is the function that enqueues subpicture_t into VLC's SPU system.
 * If your tree uses a different name, replace it.
 */
extern void spu_Queue(subpicture_t *sp);

typedef struct track_entry_t {
    int i_track_id;
    subtitle_decoder_t *p_decoder;
    bool b_primary;
} track_entry_t;

struct subtitle_manager_t {
    track_entry_t *entries;   /* dynamic array */
    size_t i_entries;

    vlc_mutex_t lock;         /* protects entries and decoder lifecycle */
};

/* Create manager */
subtitle_manager_t *SubtitleManagerCreate(void)
{
    subtitle_manager_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    /* initialize mutex */
    vlc_mutex_init(&m->lock);
    m->entries = NULL;
    m->i_entries = 0;
    return m;
}

/* Destroy manager */
void SubtitleManagerDestroy(subtitle_manager_t *m)
{
    if (!m) return;

    vlc_mutex_lock(&m->lock);
    for (size_t i = 0; i < m->i_entries; ++i) {
        if (m->entries[i].p_decoder) {
            /* destroy decoder while holding lock to avoid races where other threads
             * try to decode concurrently for this track. For extra safety, you can
             * choose to mark decoder as NULL first and then destroy outside lock.
             */
            subtitle_decoder_Destroy(m->entries[i].p_decoder);
            m->entries[i].p_decoder = NULL;
        }
    }
    free(m->entries);
    m->entries = NULL;
    m->i_entries = 0;
    vlc_mutex_unlock(&m->lock);

    vlc_mutex_destroy(&m->lock);
    free(m);
}

/* internal helper: find entry index, returns SIZE_MAX if not found */
static size_t find_entry_index_locked(subtitle_manager_t *m, int i_track_id)
{
    for (size_t i = 0; i < m->i_entries; ++i)
        if (m->entries[i].i_track_id == i_track_id)
            return i;
    return (size_t) -1;
}

/* internal helper: ensure an entry exists (allocates), caller must hold lock */
static track_entry_t *ensure_entry_locked(subtitle_manager_t *m, int i_track_id)
{
    size_t idx = find_entry_index_locked(m, i_track_id);
    if (idx != (size_t)-1)
        return &m->entries[idx];

    /* grow array */
    track_entry_t *new_entries = realloc(m->entries, (m->i_entries + 1) * sizeof(*new_entries));
    if (!new_entries)
        return NULL;
    m->entries = new_entries;
    m->entries[m->i_entries].i_track_id = i_track_id;
    m->entries[m->i_entries].p_decoder = NULL;
    m->entries[m->i_entries].b_primary = false;
    m->i_entries++;
    return &m->entries[m->i_entries - 1];
}

/* public: enable/disable */
void SubtitleManagerSetTrackEnabled(subtitle_manager_t *m, int i_track_id,
                                    const es_format_t *fmt, bool b_enable,
                                    bool b_primary)
{
    if (!m) return;

    vlc_mutex_lock(&m->lock);

    size_t idx = find_entry_index_locked(m, i_track_id);

    if (b_enable) {
        track_entry_t *e = NULL;
        if (idx == (size_t)-1) {
            e = ensure_entry_locked(m, i_track_id);
            if (!e) {
                vlc_mutex_unlock(&m->lock);
                msg_Warn(NULL, "SubtitleManager: failed to allocate entry for track %d", i_track_id);
                return;
            }
        } else {
            e = &m->entries[idx];
        }

        /* If decoder missing, create it. Creating the decoder could be expensive
         * or call into code that is not safe to call while holding the lock.
         * Option A: create decoder while holding lock (simple).
         * Option B: unlock, create decoder, re-lock and set -> safer if decoder
         * creation may block or recursively call back.
         *
         * We'll implement Option B to avoid potential deadlocks.
         */
        if (!e->p_decoder) {
            /* mark existence with null decoder temporarily - already implied */
            vlc_mutex_unlock(&m->lock);

            subtitle_decoder_t *d = subtitle_decoder_Create(fmt);
            if (!d) {
                msg_Warn(NULL, "SubtitleManager: failed to create decoder for track %d", i_track_id);
                /* nothing to rollback: just return */
                return;
            }

            /* re-lock and set decoder pointer if entry still exists */
            vlc_mutex_lock(&m->lock);
            /* find the entry again (another thread may have removed it) */
            size_t idx2 = find_entry_index_locked(m, i_track_id);
            if (idx2 == (size_t)-1) {
                /* entry disappeared: destroy decoder and return */
                subtitle_decoder_Destroy(d);
                vlc_mutex_unlock(&m->lock);
                return;
            }
            /* set decoder */
            m->entries[idx2].p_decoder = d;
            m->entries[idx2].b_primary = b_primary;
            vlc_mutex_unlock(&m->lock);
            return;
        } else {
            /* already have decoder, update primary flag */
            e->b_primary = b_primary;
            vlc_mutex_unlock(&m->lock);
            return;
        }
    } else {
        /* disable: if entry exists, destroy decoder and remove entry */
        if (idx == (size_t)-1) {
            vlc_mutex_unlock(&m->lock);
            return;
        }
        subtitle_decoder_t *d = m->entries[idx].p_decoder;
        /* remove entry from array: shift left */
        if (idx + 1 < m->i_entries)
            memmove(&m->entries[idx], &m->entries[idx+1], (m->i_entries - idx - 1) * sizeof(*m->entries));
        m->i_entries--;
        /* shrink array (optional) */
        if (m->i_entries == 0) {
            free(m->entries);
            m->entries = NULL;
        } else {
            track_entry_t *shrunk = realloc(m->entries, m->i_entries * sizeof(*m->entries));
            if (shrunk) m->entries = shrunk;
        }

        /* unlock before destroying decoder (decoder destruction may block) */
        vlc_mutex_unlock(&m->lock);
        if (d) subtitle_decoder_Destroy(d);
        return;
    }
}

/* public: decode a packet for a track (safe to be called concurrently) */
void SubtitleManagerDecodePacket(subtitle_manager_t *m, int i_track_id,
                                 const es_format_t *fmt, bool b_primary,
                                 block_t *p_pkt)
{
    if (!m || !p_pkt) return;

    /* fast path: try to find decoder under lock, if missing create it outside lock */
    vlc_mutex_lock(&m->lock);
    size_t idx = find_entry_index_locked(m, i_track_id);
    subtitle_decoder_t *decoder = NULL;
    bool had_entry = (idx != (size_t)-1);
    if (had_entry) decoder = m->entries[idx].p_decoder;
    vlc_mutex_unl
