/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* cutepiqtmkvparse: QuickTime codecs in Matroska (DESIGN §12.16).
 *
 * Matroska carries QuickTime codecs (HAP, DNxHR/DNxHD, QuickTime Animation) as
 * V_QUICKTIME tracks whose CodecPrivate is the QuickTime sample description.
 * GStreamer's matroskademux does not map them: their pads say only
 * video/x-unknown, codec-id=V_QUICKTIME, without the fourcc, size or frame
 * rate, so nothing decodes them (FFmpeg reads the same files). This parser is
 * autoplugged on those pads. It takes the track number from the stream-id
 * (matroskademux ends it with "/<track number>"), asks upstream for the
 * file's URI, reads that track's header from the file itself (Tracks only,
 * a few kilobytes), and sets the caps qtdemux gives the same stream in a
 * MOV, so the decoder the MOV gets is plugged. Frames pass through as they
 * are. */
#include <dlfcn.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <stdio.h>
#include <string.h>

GST_DEBUG_CATEGORY_STATIC (qtmkv_debug);
#define GST_CAT_DEFAULT qtmkv_debug

typedef struct {
  GstElement parent;
  GstPad *sinkpad, *srcpad;
  guint64 track;                /* 0: unknown */
  gboolean have_caps;
  gint stopping;                /* atomic: give up the HTTP request */
} CutepiQtMkv;
typedef struct { GstElementClass parent; } CutepiQtMkvClass;
GType cutepi_qtmkv_get_type (void);
G_DEFINE_TYPE (CutepiQtMkv, cutepi_qtmkv, GST_TYPE_ELEMENT);

static GstStaticPadTemplate sink_t = GST_STATIC_PAD_TEMPLATE ("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-unknown, codec-id=(string)V_QUICKTIME"));
static GstStaticPadTemplate src_t = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-hap; video/x-dnxhd; video/x-rle, layout=(string)quicktime"));

/* ---- a minimal EBML reader -------------------------------------------------- */

#define ID_SEGMENT 0x18538067
#define ID_SEEKHEAD 0x114D9B74
#define ID_SEEK 0x4DBB
#define ID_SEEKID 0x53AB
#define ID_SEEKPOSITION 0x53AC
#define ID_TRACKS 0x1654AE6B
#define ID_CLUSTER 0x1F43B675
#define ID_TRACKENTRY 0xAE
#define ID_TRACKNUMBER 0xD7
#define ID_CODECID 0x86
#define ID_CODECPRIVATE 0x63A2
#define ID_DEFAULTDURATION 0x23E383
#define ID_VIDEO 0xE0
#define ID_PIXELWIDTH 0xB0
#define ID_PIXELHEIGHT 0xBA
#define ID_DISPLAYWIDTH 0x54B0
#define ID_DISPLAYHEIGHT 0x54BA
#define ID_DISPLAYUNIT 0x54B2
#define ID_COLOUR 0x55B0
#define ID_MATRIX 0x55B1
#define ID_RANGE 0x55B9
#define ID_TRANSFER 0x55BA
#define ID_PRIMARIES 0x55BB
#define UNKNOWN_SIZE G_MAXUINT64

/* An EBML variable-length integer at p (n bytes left): its value (the length
 * marker kept for IDs, removed for sizes) and length, or 0 on error. */
static int
vint (const guint8 * p, gsize n, gboolean keep_marker, guint64 * v)
{
  if (n == 0 || p[0] == 0) return 0;
  int len = 1;
  while (!(p[0] & (0x80 >> (len - 1)))) len++;
  if ((gsize) len > n || len > 8) return 0;
  guint64 x = keep_marker ? p[0] : (p[0] & (0xFF >> len));
  gboolean all_ones = (p[0] | (0xFF << (8 - len))) == 0xFF;
  for (int i = 1; i < len; i++) {
    x = (x << 8) | p[i];
    all_ones = all_ones && p[i] == 0xFF;
  }
  *v = (!keep_marker && all_ones) ? UNKNOWN_SIZE : x;
  return len;
}

static guint64
uint_be (const guint8 * p, guint64 n)
{
  guint64 x = 0;
  for (guint64 i = 0; i < n && i < 8; i++) x = (x << 8) | p[i];
  return x;
}

typedef struct {
  guint64 num, width, height, disp_w, disp_h, disp_unit, default_duration;
  guint64 matrix, range, transfer, primaries;
  gboolean has_colour;
  gboolean quicktime;
  const guint8 *priv;
  gsize priv_len;
} Track;

/* One TrackEntry's fields. */
static void
parse_track (const guint8 * p, gsize n, Track * t)
{
  memset (t, 0, sizeof *t);
  for (gsize o = 0; o < n;) {
    guint64 id, sz;
    int a = vint (p + o, n - o, TRUE, &id); if (!a) return;
    int b = vint (p + o + a, n - o - a, FALSE, &sz); if (!b) return;
    o += a + b;
    if (sz > n - o) return;
    const guint8 *d = p + o;
    switch (id) {
      case ID_TRACKNUMBER: t->num = uint_be (d, sz); break;
      case ID_CODECID: t->quicktime = sz >= 11 && memcmp (d, "V_QUICKTIME", 11) == 0; break;
      case ID_CODECPRIVATE: t->priv = d; t->priv_len = sz; break;
      case ID_DEFAULTDURATION: t->default_duration = uint_be (d, sz); break;
      case ID_VIDEO:
        for (gsize v = 0; v < sz;) {
          guint64 vid, vsz;
          int c = vint (d + v, sz - v, TRUE, &vid); if (!c) break;
          int e = vint (d + v + c, sz - v - c, FALSE, &vsz); if (!e) break;
          v += c + e;
          if (vsz > sz - v) break;
          const guint8 *vd = d + v;
          if (vid == ID_PIXELWIDTH) t->width = uint_be (vd, vsz);
          else if (vid == ID_PIXELHEIGHT) t->height = uint_be (vd, vsz);
          else if (vid == ID_DISPLAYWIDTH) t->disp_w = uint_be (vd, vsz);
          else if (vid == ID_DISPLAYHEIGHT) t->disp_h = uint_be (vd, vsz);
          else if (vid == ID_DISPLAYUNIT) t->disp_unit = uint_be (vd, vsz);
          else if (vid == ID_COLOUR) {
            t->has_colour = TRUE;
            for (gsize co = 0; co < vsz;) {
              guint64 cid, csz;
              int ca = vint (vd + co, vsz - co, TRUE, &cid); if (!ca) break;
              int cb = vint (vd + co + ca, vsz - co - ca, FALSE, &csz); if (!cb) break;
              co += ca + cb;
              if (csz > vsz - co) break;
              if (cid == ID_MATRIX) t->matrix = uint_be (vd + co, csz);
              else if (cid == ID_RANGE) t->range = uint_be (vd + co, csz);
              else if (cid == ID_TRANSFER) t->transfer = uint_be (vd + co, csz);
              else if (cid == ID_PRIMARIES) t->primaries = uint_be (vd + co, csz);
              co += csz;
            }
          }
          v += vsz;
        }
        break;
    }
    o += sz;
  }
}

/* The caps qtdemux gives a QuickTime sample description, or NULL. */
static GstCaps *
caps_for (const Track * t)
{
  const guint8 *p = t->priv;
  gsize n = t->priv_len;
  if (!p || n < 4) return NULL;
  /* The sample description, with or without its leading size field. */
  gboolean sized = n >= 8 && GST_READ_UINT32_BE (p) <= n + 4 && g_ascii_isprint (p[4]) && g_ascii_isprint (p[7]);
  const guint8 *desc = sized ? p + 4 : p;
  gsize dn = sized ? n - 4 : n;
  gchar fourcc[5] = { desc[0], desc[1], desc[2], desc[3], 0 };
  GstCaps *c = NULL;
  if (g_str_has_prefix (fourcc, "Hap"))
    c = gst_caps_new_simple ("video/x-hap", "variant", G_TYPE_STRING, fourcc, NULL);
  else if (strcmp (fourcc, "AVdh") == 0 || strcmp (fourcc, "AVdn") == 0)
    c = gst_caps_new_empty_simple ("video/x-dnxhd");   /* DNxHR / DNxHD */
  else if (strcmp (fourcc, "rle ") == 0) {
    /* depth: 78 bytes into the description (after the fourcc). */
    /* FFmpeg's Matroska muxer writes the description zeroed after the
     * fourcc: no depth, and the decoder cannot tell RGB from ARGB. */
    int depth = dn >= 80 ? GST_READ_UINT16_BE (desc + 78) : 0;
    if (depth == 0) {
      GST_WARNING ("V_QUICKTIME track %" G_GUINT64_FORMAT ": QuickTime Animation without a depth", t->num);
      return NULL;
    }
    c = gst_caps_new_simple ("video/x-rle", "layout", G_TYPE_STRING, "quicktime", "depth", G_TYPE_INT, depth, NULL);
  }
  if (!c) {
    GST_WARNING ("V_QUICKTIME track %" G_GUINT64_FORMAT ": fourcc '%s' not mapped", t->num, fourcc);
    return NULL;
  }
  if (t->width && t->height)
    gst_caps_set_simple (c, "width", G_TYPE_INT, (gint) t->width, "height", G_TYPE_INT, (gint) t->height, NULL);
  if (t->default_duration) {
    gint fn = 0, fd = 1;
    if (gst_video_guess_framerate (t->default_duration, &fn, &fd))
      gst_caps_set_simple (c, "framerate", GST_TYPE_FRACTION, fn, fd, NULL);
    else {
      gst_util_double_to_fraction (1e9 / (gdouble) t->default_duration, &fn, &fd);
      gst_caps_set_simple (c, "framerate", GST_TYPE_FRACTION, fn, fd, NULL);
    }
  }
  gint par_n = 1, par_d = 1;
  if (t->disp_unit == 0 && t->disp_w > 0 && t->disp_h > 0 && t->width > 0 && t->height > 0 &&
      (t->disp_w != t->width || t->disp_h != t->height))
    gst_util_fraction_multiply ((gint) t->disp_w, (gint) t->disp_h, (gint) t->height, (gint) t->width, &par_n, &par_d);
  gst_caps_set_simple (c, "pixel-aspect-ratio", GST_TYPE_FRACTION, par_n, par_d, NULL);
  if (t->has_colour) {
    GstVideoColorimetry col = { GST_VIDEO_COLOR_RANGE_UNKNOWN, GST_VIDEO_COLOR_MATRIX_UNKNOWN,
      GST_VIDEO_TRANSFER_UNKNOWN, GST_VIDEO_COLOR_PRIMARIES_UNKNOWN };
    if (t->range == 1) col.range = GST_VIDEO_COLOR_RANGE_16_235;
    else if (t->range == 2) col.range = GST_VIDEO_COLOR_RANGE_0_255;
    if (t->matrix && t->matrix != 2) col.matrix = gst_video_color_matrix_from_iso ((guint) t->matrix);
    if (t->transfer && t->transfer != 2) col.transfer = gst_video_transfer_function_from_iso ((guint) t->transfer);
    if (t->primaries && t->primaries != 2) col.primaries = gst_video_color_primaries_from_iso ((guint) t->primaries);
    gchar *cs = gst_video_colorimetry_to_string (&col);
    if (cs) {
      gst_caps_set_simple (c, "colorimetry", G_TYPE_STRING, cs, NULL);
      g_free (cs);
    }
  }
  return c;
}

static gboolean
seekhead_tracks_pos (const guint8 * d, gsize sz, guint64 * out)
{
  for (gsize o = 0; o < sz;) {
    guint64 id, esz;
    int a = vint (d + o, sz - o, TRUE, &id); if (!a) break;
    int b = vint (d + o + a, sz - o - a, FALSE, &esz); if (!b) break;
    o += a + b;
    if (esz > sz - o) break;
    if (id == ID_SEEK) {
      guint64 sid = 0, spos = G_MAXUINT64;
      for (gsize so = 0; so < esz;) {
        guint64 fid, fsz;
        int fa = vint (d + o + so, esz - so, TRUE, &fid); if (!fa) break;
        int fb = vint (d + o + so + fa, esz - so - fa, FALSE, &fsz); if (!fb) break;
        so += fa + fb;
        if (fsz > esz - so) break;
        if (fid == ID_SEEKID) sid = uint_be (d + o + so, fsz);
        else if (fid == ID_SEEKPOSITION) spos = uint_be (d + o + so, fsz);
        so += fsz;
      }
      if (sid == ID_TRACKS && spos != G_MAXUINT64) { *out = spos; return TRUE; }
    }
    o += esz;
  }
  return FALSE;
}

/* Parse EBML Segment -> Tracks -> TrackEntry from an in-memory Matroska prefix. */
GstCaps *
cutepi_qtmkv_caps_from_mem (const guint8 * data, gsize len, guint64 track)
{
  if (!data || len < 4) return NULL;
  GstCaps *caps = NULL;
  guint64 pos = 0, end = len, seg_body = 0, tracks_rel = G_MAXUINT64;
  gboolean jumped = FALSE;
  for (int steps = 0; steps < 64 && !caps; steps++) {
    if (pos >= len || len - pos < 2) break;
    guint64 id, sz;
    int a = vint (data + pos, (gsize) (len - pos), TRUE, &id); if (!a) break;
    int b = vint (data + pos + a, (gsize) (len - pos - a), FALSE, &sz); if (!b) break;
    guint64 body = pos + a + b;
    if (body > len) break;
    if (id == ID_SEGMENT) {
      pos = seg_body = body;
      end = (sz == UNKNOWN_SIZE || sz > len - body) ? len : body + sz;
      continue;
    }
    if (id == ID_SEEKHEAD && sz <= len - body && tracks_rel == G_MAXUINT64)
      seekhead_tracks_pos (data + body, (gsize) sz, &tracks_rel);
    if (id == ID_CLUSTER || sz == UNKNOWN_SIZE || body >= end) {
      if (!jumped && seg_body && tracks_rel != G_MAXUINT64 && tracks_rel <= len - seg_body) {
        pos = seg_body + tracks_rel;
        jumped = TRUE;
        continue;
      }
      break;
    }
    if (id == ID_TRACKS && sz < 4 * 1024 * 1024) {
      if (sz > len - body) break;
      const guint8 *buf = data + body;
      for (gsize o = 0; o < sz && !caps;) {
        guint64 eid, esz;
        int c = vint (buf + o, sz - o, TRUE, &eid); if (!c) break;
        int e = vint (buf + o + c, sz - o - c, FALSE, &esz); if (!e) break;
        o += c + e;
        if (esz > sz - o) break;
        if (eid == ID_TRACKENTRY) {
          Track t;
          parse_track (buf + o, esz, &t);
          if (t.quicktime && (track == 0 || t.num == track)) caps = caps_for (&t);
        }
        o += esz;
      }
      break;
    }
    if (sz > end - body) break;
    pos = body + sz;
  }
  return caps;
}

/* The caps for V_QUICKTIME track number track (0: the first such track) of
 * the Matroska file at path, or NULL. */
GstCaps *
cutepi_qtmkv_caps_from_file (const gchar * path, guint64 track)
{
  GMappedFile *m = g_mapped_file_new (path, FALSE, NULL);
  if (!m) return NULL;
  GstCaps *caps = cutepi_qtmkv_caps_from_mem ((const guint8 *) g_mapped_file_get_contents (m), g_mapped_file_get_length (m), track);
  g_mapped_file_unref (m);
  return caps;
}

/* ---- HTTP(S) prefix fetch via dlopen("libcurl.so.4") ------------------------ */

typedef struct {
  GByteArray *ba;
  gsize max_bytes;
  gboolean capped;
} CurlBuf;

static size_t
curl_write_cb (char *ptr, size_t size, size_t nmemb, void *userdata)
{
  CurlBuf *cb = userdata;
  if (size && nmemb > G_MAXSIZE / size) return 0;
  gsize n = size * nmemb;
  if (cb->ba->len >= cb->max_bytes) { cb->capped = TRUE; return 0; }
  gsize take = MIN (n, cb->max_bytes - cb->ba->len);
  g_byte_array_append (cb->ba, (const guint8 *) ptr, (guint) take);
  if (take < n) { cb->capped = TRUE; return 0; }
  return n;
}

static int
curl_progress_cb (void *stopping, gint64 dt, gint64 dn, gint64 ut, gint64 un)
{
  return g_atomic_int_get ((gint *) stopping);
}

static GByteArray *
fetch_http_prefix (const gchar * uri, gsize max_bytes, gint * stopping)
{
  static struct {
    gsize once;
    int loaded;
    void *(*init) (void);
    int (*setopt) (void *, int, ...);
    int (*perform) (void *);
    void (*cleanup) (void *);
  } C;
  if (g_once_init_enter (&C.once)) {
    void *h = dlopen ("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    int ok = 0;
    if (h) {
      *(void **) &C.init = dlsym (h, "curl_easy_init");
      *(void **) &C.setopt = dlsym (h, "curl_easy_setopt");
      *(void **) &C.perform = dlsym (h, "curl_easy_perform");
      *(void **) &C.cleanup = dlsym (h, "curl_easy_cleanup");
      ok = C.init && C.setopt && C.perform && C.cleanup;
    }
    C.loaded = ok;
    g_once_init_leave (&C.once, 1);
  }
  if (!C.loaded || !max_bytes) return NULL;
  void *curl = C.init ();
  if (!curl) return NULL;
  CurlBuf cb = { g_byte_array_sized_new ((guint) MIN (max_bytes, 262144)), max_bytes, FALSE };
  gchar *range = g_strdup_printf ("0-%" G_GSIZE_FORMAT, max_bytes - 1);
  /* Stable libcurl numeric CURLOPT_* constants */
  C.setopt (curl, 10002, uri);           /* CURLOPT_URL */
  C.setopt (curl, 10007, range);         /* CURLOPT_RANGE */
  C.setopt (curl, 20011, curl_write_cb); /* CURLOPT_WRITEFUNCTION */
  C.setopt (curl, 10001, &cb);           /* CURLOPT_WRITEDATA */
  C.setopt (curl, 20219, curl_progress_cb); /* CURLOPT_XFERINFOFUNCTION: also called while nothing arrives */
  C.setopt (curl, 10057, stopping);      /* CURLOPT_XFERINFODATA */
  C.setopt (curl, 43, 0L);               /* CURLOPT_NOPROGRESS */
  C.setopt (curl, 13, 10L);              /* CURLOPT_TIMEOUT */
  C.setopt (curl, 45, 1L);               /* CURLOPT_FAILONERROR */
  C.setopt (curl, 52, 1L);               /* CURLOPT_FOLLOWLOCATION */
  C.setopt (curl, 68, 5L);               /* CURLOPT_MAXREDIRS */
  C.setopt (curl, 99, 1L);               /* CURLOPT_NOSIGNAL */
  C.setopt (curl, 10318, "http,https");  /* CURLOPT_PROTOCOLS_STR */
  int rc = C.perform (curl);
  g_free (range);
  C.cleanup (curl);
  if ((rc != 0 && !cb.capped) || cb.ba->len == 0) {
    g_byte_array_unref (cb.ba);
    return NULL;
  }
  return cb.ba;
}

static GstCaps *
caps_from_http (const gchar * uri, guint64 track, gint * stopping)
{
  static const gsize sizes[] = { 262144, 4 * 1024 * 1024 };
  for (int i = 0; i < 2; i++) {
    GByteArray *ba = fetch_http_prefix (uri, sizes[i], stopping);
    if (!ba) return NULL;
    GstCaps *caps = cutepi_qtmkv_caps_from_mem (ba->data, ba->len, track);
    gsize got = ba->len;
    g_byte_array_unref (ba);
    if (caps || got < sizes[i])
      return caps;
  }
  return NULL;
}

/* ---- the element ------------------------------------------------------------ */

static gboolean
qtmkv_set_caps (CutepiQtMkv * q)
{
  GstQuery *uq = gst_query_new_uri ();
  gchar *uri = NULL;
  if (gst_pad_peer_query (q->sinkpad, uq)) gst_query_parse_uri (uq, &uri);
  gst_query_unref (uq);
  gchar *path = uri ? g_filename_from_uri (uri, NULL, NULL) : NULL;
  GstCaps *caps = NULL;
  if (path)
    caps = cutepi_qtmkv_caps_from_file (path, q->track);
  else if (uri && (g_str_has_prefix (uri, "http://") || g_str_has_prefix (uri, "https://")))
    caps = caps_from_http (uri, q->track, &q->stopping);
  if (!caps) {
    GST_ELEMENT_ERROR (q, STREAM, CODEC_NOT_FOUND, ("QuickTime codec in Matroska not recognised"),
        ("uri %s, track %" G_GUINT64_FORMAT, uri ? uri : "(none)", q->track));
    g_free (uri); g_free (path);
    return FALSE;
  }
  GST_INFO_OBJECT (q, "track %" G_GUINT64_FORMAT " of %s: %" GST_PTR_FORMAT, q->track, path ? path : uri, caps);
  g_free (uri); g_free (path);
  gboolean ok = gst_pad_push_event (q->srcpad, gst_event_new_caps (caps));
  gst_caps_unref (caps);
  q->have_caps = ok;
  return ok;
}

static gboolean
qtmkv_sink_event (GstPad * pad, GstObject * parent, GstEvent * ev)
{
  CutepiQtMkv *q = (CutepiQtMkv *) parent;
  switch (GST_EVENT_TYPE (ev)) {
    case GST_EVENT_STREAM_START: {
      const gchar *sid = NULL;
      gst_event_parse_stream_start (ev, &sid);
      const gchar *slash = sid ? strrchr (sid, '/') : NULL;
      q->have_caps = FALSE;     /* another file's track may follow (gapless playlists) */
      q->track = slash ? g_ascii_strtoull (slash + 1, NULL, 10) : 0;
      return gst_pad_event_default (pad, parent, ev);
    }
    case GST_EVENT_CAPS:
      gst_event_unref (ev);
      return q->have_caps || qtmkv_set_caps (q);
    default:
      return gst_pad_event_default (pad, parent, ev);
  }
}

static GstFlowReturn
qtmkv_chain (GstPad * pad, GstObject * parent, GstBuffer * b)
{
  CutepiQtMkv *q = (CutepiQtMkv *) parent;
  if (!q->have_caps) { gst_buffer_unref (b); return GST_FLOW_NOT_NEGOTIATED; }
  return gst_pad_push (q->srcpad, b);
}

static GstStateChangeReturn
qtmkv_change_state (GstElement * e, GstStateChange t)
{
  CutepiQtMkv *q = (CutepiQtMkv *) e;
  if (t == GST_STATE_CHANGE_READY_TO_PAUSED) q->have_caps = FALSE;
  g_atomic_int_set (&q->stopping, t == GST_STATE_CHANGE_PAUSED_TO_READY);
  return GST_ELEMENT_CLASS (cutepi_qtmkv_parent_class)->change_state (e, t);
}

static void
cutepi_qtmkv_class_init (CutepiQtMkvClass * k)
{
  GST_ELEMENT_CLASS (k)->change_state = qtmkv_change_state;
  gst_element_class_add_static_pad_template (GST_ELEMENT_CLASS (k), &sink_t);
  gst_element_class_add_static_pad_template (GST_ELEMENT_CLASS (k), &src_t);
  gst_element_class_set_static_metadata (GST_ELEMENT_CLASS (k), "CuTePi QuickTime-in-Matroska parser",
      "Codec/Parser/Video", "Caps for Matroska V_QUICKTIME tracks (HAP, DNxHR, QuickTime Animation) from the track header",
      "CuTePi");
}

static void
cutepi_qtmkv_init (CutepiQtMkv * q)
{
  q->sinkpad = gst_pad_new_from_static_template (&sink_t, "sink");
  gst_pad_set_chain_function (q->sinkpad, qtmkv_chain);
  gst_pad_set_event_function (q->sinkpad, qtmkv_sink_event);
  gst_element_add_pad (GST_ELEMENT (q), q->sinkpad);
  q->srcpad = gst_pad_new_from_static_template (&src_t, "src");
  gst_pad_use_fixed_caps (q->srcpad);
  gst_element_add_pad (GST_ELEMENT (q), q->srcpad);
}

int
cutepi_qtmkv_register (GstPlugin * plugin)
{
  GST_DEBUG_CATEGORY_INIT (qtmkv_debug, "cutepiqtmkvparse", 0, "CuTePi QuickTime-in-Matroska parser");
  return gst_element_register (plugin, "cutepiqtmkvparse", GST_RANK_PRIMARY, cutepi_qtmkv_get_type ());
}

#ifdef STANDALONE_PLUGIN
/* Standalone GStreamer plugin build (see this folder's Makefile). */
#ifndef PACKAGE
#define PACKAGE "cutepiqtmkvparse"
#endif
static gboolean
plugin_init (GstPlugin * p)
{
  return cutepi_qtmkv_register (p);
}
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepiqtmkvparse, "Caps for QuickTime codecs (HAP, DNxHR, QuickTime Animation) in Matroska", plugin_init, "1.0", "LGPL",
    "raspberry-pi-video-codec-performance", "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")
#endif
