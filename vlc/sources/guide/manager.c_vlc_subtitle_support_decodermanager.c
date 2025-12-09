*** Begin Patch
*** Add File: modules/subtitles/manager.c
+/*
+ * Simple subtitle decoder manager to allow per-track decoder instances.
+ * This is a compact skeleton to integrate with VLC 3.0.21 subtitle flow.
+ *
+ * Key ideas:
+ *  - Keep a small hash/dynarray of decoder pointers indexed by track id.
+ *  - When a track becomes enabled, create its decoder; when disabled, destroy it.
+ *  - When decoding packets for a track, tag resulting subpicture_t with i_track_id and i_layer.
+ */
+#include <vlc_common.h>
+#include <vlc_subpicture.h>
+#include "subtitle_decoder.h" /* hypothetical existing header for decoder API */
+
+/* Simple map entry */
+typedef struct track_decoder_entry_t {
+    int i_track_id;
+    subtitle_decoder_t *p_decoder;
+} track_decoder_entry_t;
+
+/* Very small manager (NOT thread-safe skeleton) */
+typedef struct subtitle_manager_t {
+    track_decoder_entry_t *entries;
+    size_t i_entries;
+} subtitle_manager_t;
+
+subtitle_manager_t *SubtitleManagerCreate(void)
+{
+    subtitle_manager_t *m = calloc(1, sizeof(*m));
+    return m;
+}
+
+void SubtitleManagerDestroy(subtitle_manager_t *m)
+{
+    if (!m) return;
+    for (size_t i = 0; i < m->i_entries; ++i) {
+        if (m->entries[i].p_decoder)
+            subtitle_decoder_Destroy(m->entries[i].p_decoder);
+    }
+    free(m->entries);
+    free(m);
+}
+
+/* ensure exists */
+static subtitle_decoder_t *ensure_decoder(subtitle_manager_t *m, int i_track_id, const es_format_t *fmt, bool b_primary)
+{
+    for (size_t i = 0; i < m->i_entries; ++i) {
+        if (m->entries[i].i_track_id == i_track_id)
+            return m->entries[i].p_decoder;
+    }
+    /* create new entry */
+    track_decoder_entry_t *new_entries = realloc(m->entries, (m->i_entries + 1) * sizeof(*new_entries));
+    if (!new_entries) return NULL;
+    m->entries = new_entries;
+    m->entries[m->i_entries].i_track_id = i_track_id;
+    m->entries[m->i_entries].p_decoder = subtitle_decoder_Create(fmt);
+    subtitle_decoder_t *d = m->entries[m->i_entries].p_decoder;
+    m->i_entries++;
+    return d;
+}
+
+/* destroy decoder for a track */
+static void destroy_decoder(subtitle_manager_t *m, int i_track_id)
+{
+    for (size_t i = 0; i < m->i_entries; ++i) {
+        if (m->entries[i].i_track_id == i_track_id) {
+            subtitle_decoder_Destroy(m->entries[i].p_decoder);
+            /* compact array */
+            if (i + 1 < m->i_entries)
+                memmove(&m->entries[i], &m->entries[i+1], (m->i_entries - i - 1) * sizeof(*m->entries));
+            m->i_entries--;
+            m->entries = realloc(m->entries, m->i_entries * sizeof(*m->entries));
+            return;
+        }
+    }
+}
+
+/*
+ * Called by input/demux layer when a packet for a subtitle track is available.
+ * This skeleton assumes the caller provides the track id, whether it's primary,
+ * the es_format_t for that track, and the packet payload.
+ */
+void SubtitleManagerDecodePacket(subtitle_manager_t *m, int i_track_id, const es_format_t *fmt,
+                                 bool b_primary, block_t *p_pkt)
+{
+    subtitle_decoder_t *decoder = ensure_decoder(m, i_track_id, fmt, b_primary);
+    if (!decoder) return;
+    subpicture_t *sp = subtitle_decoder_Decode(decoder, p_pkt);
+    if (!sp) return;
+    sp->i_track_id = i_track_id;
+    sp->i_layer = b_primary ? 0 : 1;
+    /* push to existing subpicture queue API (spu_Queue or similar) */
+    spu_Queue(sp);
+}
+
*** End Patch
