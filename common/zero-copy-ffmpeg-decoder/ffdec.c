/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* FFmpeg's software decoders as GStreamer elements that pass the decoded picture on without copying it.
 *
 * gst-libav (avdec_*) copies every picture into a GStreamer buffer. On a Raspberry Pi 4 the memory bus is the limit at
 * 2160p, and that copy costs about a third of the frame rate. Here each plane of FFmpeg's own reference-counted
 * picture is wrapped as GstMemory and described with a GstVideoMeta. Downstream elements that do not take the meta
 * get a copy, as before. One element per codec (the table below). */
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/gstvideodecoder.h>
#include "../aligned_pool.h"
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <math.h>
#include <string.h>

GST_DEBUG_CATEGORY_STATIC (ffdec_debug);
#define GST_CAT_DEFAULT ffdec_debug

typedef struct {
  const char *element, *title;
  enum AVCodecID id;
  const char *caps;
  gboolean reorders;    /* has B-frames: pictures leave in another order than packets arrive */
} Codec;

static const Codec codecs[] = {
  {"cutepitheoradec", "Theora", AV_CODEC_ID_THEORA, "video/x-theora", FALSE},
  {"cutepivp8dec", "VP8", AV_CODEC_ID_VP8, "video/x-vp8", FALSE},
  {"cutepivp9dec", "VP9", AV_CODEC_ID_VP9, "video/x-vp9", FALSE},
  {"cutepimpeg2dec", "MPEG-1/2", AV_CODEC_ID_MPEG2VIDEO,
      "video/mpeg, mpegversion=(int)[1, 2], systemstream=(boolean)false, parsed=(boolean)true", TRUE},
  {"cutepimpeg4dec", "MPEG-4 ASP", AV_CODEC_ID_MPEG4,
      "video/mpeg, mpegversion=(int)4, systemstream=(boolean)false; video/x-divx, divxversion=(int)[4, 5]; video/x-xvid", TRUE},
  /* only what the Pi's H.264 hardware cannot do: the hardware element does not say so in its caps, and then fails */
#define H264 "video/x-h264, stream-format=(string){ avc, avc3, byte-stream }, alignment=(string)au, "
  {"cutepih264dec", "H.264", AV_CODEC_ID_H264,
      H264 "width=(int)[1921, MAX]; " H264 "height=(int)[1921, MAX]; "
      H264 "profile=(string){ high-10, progressive-high-10, high-10-intra, high-4:2:2, high-4:2:2-intra, high-4:4:4, high-4:4:4-intra, cavlc-4:4:4-intra }", TRUE},
  {"cutepiwmv2dec", "Windows Media Video 8", AV_CODEC_ID_WMV2, "video/x-wmv, wmvversion=(int)2", FALSE},
  {"cutepidnxhddec", "DNxHD/DNxHR", AV_CODEC_ID_DNXHD, "video/x-dnxhd", FALSE},
  {"cutepiproresdec", "ProRes", AV_CODEC_ID_PRORES, "video/x-prores", FALSE},
  {"cutepiffv1dec", "FFV1", AV_CODEC_ID_FFV1, "video/x-ffv, ffvversion=(int)1", FALSE},
  {"cutepinotchlcdec", "NotchLC", AV_CODEC_ID_NOTCHLC, "video/x-gst-fourcc-nclc; video/x-gst-fourcc-nlc1", FALSE},
  {"cutepidxvdec", "Resolume DXV", AV_CODEC_ID_DXV,
      "video/x-gst-fourcc-DXDI; video/x-gst-fourcc-DXDA; video/x-gst-fourcc-DXD3; video/x-gst-fourcc-DXD5; "
      "video/x-gst-fourcc-DXD1; video/x-gst-fourcc-DXDY; video/x-gst-fourcc-DXD2", FALSE},
  {"cutepivc1dec", "VC-1", AV_CODEC_ID_VC1, "video/x-wmv, wmvversion=(int)3, format=(string){ WVC1, WMVA }", TRUE},
  {"cutepiwmv3dec", "Windows Media Video 9", AV_CODEC_ID_WMV3, "video/x-wmv, wmvversion=(int)3, format=(string)WMV3", TRUE},
  {"cutepij2kdec", "JPEG 2000 / Cinema DCP", AV_CODEC_ID_JPEG2000, "image/x-j2c; image/x-jpc; image/jp2", FALSE},
  {"cutepiutvideodec", "Ut Video", AV_CODEC_ID_UTVIDEO,
      "video/x-gst-fourcc-ULRA; video/x-gst-fourcc-ULRG; video/x-gst-fourcc-ULY0; video/x-gst-fourcc-ULY2; "
      "video/x-gst-fourcc-ULY4; video/x-gst-fourcc-ULH0; video/x-gst-fourcc-ULH2; video/x-gst-fourcc-ULH4; "
      "video/x-gst-fourcc-UQY0; video/x-gst-fourcc-UQY2; video/x-gst-fourcc-UQRA; video/x-gst-fourcc-UQRG; "
      "video/x-gst-fourcc-UMY2; video/x-gst-fourcc-UMH2; video/x-gst-fourcc-UMY4; video/x-gst-fourcc-UMH4; "
      "video/x-gst-fourcc-UMRA; video/x-gst-fourcc-UMRG", FALSE},     /* not AVI or MKV: GStreamer's demuxers leave out the picture size */
  {"cutepimagicyuvdec", "MagicYUV", AV_CODEC_ID_MAGICYUV,
      "video/x-gst-fourcc-MAGY; video/x-gst-fourcc-M8RG; video/x-gst-fourcc-M8RA; video/x-gst-fourcc-M8G0; "
      "video/x-gst-fourcc-M8Y0; video/x-gst-fourcc-M8Y2; video/x-gst-fourcc-M8Y4; video/x-gst-fourcc-M8YA; "
      "video/x-gst-fourcc-M0RG; video/x-gst-fourcc-M0RA; video/x-gst-fourcc-M0R0; video/x-gst-fourcc-M0G0; "
      "video/x-gst-fourcc-M0Y0; video/x-gst-fourcc-M0Y2; video/x-gst-fourcc-M0Y4; video/x-gst-fourcc-M2RA; "
      "video/x-gst-fourcc-M2RG; "
      "video/x-unknown, codec-id=(string)V_MS/VFW/FOURCC, fourcc=(string){ MAGY, M8RG, M8RA, M8G0, M8Y0, M8Y2, M8Y4, M8YA, M0RG, M0RA, M0R0, M0G0, M0Y0, M0Y2, M0Y4, M2RA, M2RG }; "
      "video/x-avi-unknown, fourcc=(int){ 1497841997, 1196570701, 1095907405, 809973837, 811153485, 844707917, 878262349, 1096366157, 1196568653, 1095905357, 810692685, 809971789, 811151437, 844705869, 878260301, 1095905869, 1196569165 }", FALSE},
  {"cutepispeedhqdec", "NewTek SpeedHQ", AV_CODEC_ID_SPEEDHQ, "video/x-speedhq", FALSE},
  {"cutepidvdec", "DV / DVCPRO", AV_CODEC_ID_DVVIDEO,
      "video/x-dv, systemstream=(boolean)false; video/x-gst-fourcc-dvhp; video/x-gst-fourcc-dvhq; video/x-gst-fourcc-dvh1; "
      "video/x-gst-fourcc-dvh2; video/x-gst-fourcc-dvh3; video/x-gst-fourcc-dvh4; video/x-gst-fourcc-dvh6", FALSE},
  {"cutepihuffyuvdec", "HuffYUV", AV_CODEC_ID_HUFFYUV, "video/x-huffyuv", FALSE},
  {"cutepivvcdec", "VVC / H.266", AV_CODEC_ID_VVC,
      "video/x-h266, stream-format=(string){ vvc1, vvi1, byte-stream }, alignment=(string)au", TRUE},
};

static const struct { enum AVPixelFormat av; GstVideoFormat gst; } formats[] = {
  {AV_PIX_FMT_YUV420P, GST_VIDEO_FORMAT_I420}, {AV_PIX_FMT_YUVJ420P, GST_VIDEO_FORMAT_I420},
  {AV_PIX_FMT_YUV422P, GST_VIDEO_FORMAT_Y42B}, {AV_PIX_FMT_YUVJ422P, GST_VIDEO_FORMAT_Y42B},
  {AV_PIX_FMT_YUV444P, GST_VIDEO_FORMAT_Y444}, {AV_PIX_FMT_YUVJ444P, GST_VIDEO_FORMAT_Y444},
  {AV_PIX_FMT_YUV411P, GST_VIDEO_FORMAT_Y41B}, {AV_PIX_FMT_YUV410P, GST_VIDEO_FORMAT_YUV9},
  {AV_PIX_FMT_YUV420P10LE, GST_VIDEO_FORMAT_I420_10LE}, {AV_PIX_FMT_YUV420P12LE, GST_VIDEO_FORMAT_I420_12LE},
  {AV_PIX_FMT_YUV422P10LE, GST_VIDEO_FORMAT_I422_10LE}, {AV_PIX_FMT_YUV422P12LE, GST_VIDEO_FORMAT_I422_12LE},
  {AV_PIX_FMT_YUV444P10LE, GST_VIDEO_FORMAT_Y444_10LE}, {AV_PIX_FMT_YUV444P12LE, GST_VIDEO_FORMAT_Y444_12LE},
  {AV_PIX_FMT_YUV444P16LE, GST_VIDEO_FORMAT_Y444_16LE},
  {AV_PIX_FMT_YUVA420P, GST_VIDEO_FORMAT_A420}, {AV_PIX_FMT_YUVA420P10LE, GST_VIDEO_FORMAT_A420_10LE},
  {AV_PIX_FMT_YUVA422P, GST_VIDEO_FORMAT_A422}, {AV_PIX_FMT_YUVA422P10LE, GST_VIDEO_FORMAT_A422_10LE},
  {AV_PIX_FMT_YUVA422P12LE, GST_VIDEO_FORMAT_A422_12LE},
  {AV_PIX_FMT_YUVA444P, GST_VIDEO_FORMAT_A444}, {AV_PIX_FMT_YUVA444P10LE, GST_VIDEO_FORMAT_A444_10LE},
  {AV_PIX_FMT_YUVA444P12LE, GST_VIDEO_FORMAT_A444_12LE}, {AV_PIX_FMT_YUVA444P16LE, GST_VIDEO_FORMAT_A444_16LE},
  {AV_PIX_FMT_GBRP, GST_VIDEO_FORMAT_GBR}, {AV_PIX_FMT_GBRP10LE, GST_VIDEO_FORMAT_GBR_10LE},
  {AV_PIX_FMT_GBRP12LE, GST_VIDEO_FORMAT_GBR_12LE}, {AV_PIX_FMT_GBRP16LE, GST_VIDEO_FORMAT_GBR_16LE},
  {AV_PIX_FMT_GBRAP, GST_VIDEO_FORMAT_GBRA}, {AV_PIX_FMT_GBRAP10LE, GST_VIDEO_FORMAT_GBRA_10LE},
  {AV_PIX_FMT_GBRAP12LE, GST_VIDEO_FORMAT_GBRA_12LE},
  {AV_PIX_FMT_YUVA420P16LE, GST_VIDEO_FORMAT_A420_16LE}, {AV_PIX_FMT_YUVA422P16LE, GST_VIDEO_FORMAT_A422_16LE},
  {AV_PIX_FMT_YUYV422, GST_VIDEO_FORMAT_YUY2}, {AV_PIX_FMT_UYVY422, GST_VIDEO_FORMAT_UYVY},
  {AV_PIX_FMT_RGB24, GST_VIDEO_FORMAT_RGB}, {AV_PIX_FMT_BGR24, GST_VIDEO_FORMAT_BGR},
  {AV_PIX_FMT_RGBA, GST_VIDEO_FORMAT_RGBA}, {AV_PIX_FMT_BGRA, GST_VIDEO_FORMAT_BGRA},
  {AV_PIX_FMT_ARGB, GST_VIDEO_FORMAT_ARGB}, {AV_PIX_FMT_ABGR, GST_VIDEO_FORMAT_ABGR},
  {AV_PIX_FMT_RGB0, GST_VIDEO_FORMAT_RGBx}, {AV_PIX_FMT_BGR0, GST_VIDEO_FORMAT_BGRx},
  {AV_PIX_FMT_0RGB, GST_VIDEO_FORMAT_xRGB}, {AV_PIX_FMT_0BGR, GST_VIDEO_FORMAT_xBGR},
  {AV_PIX_FMT_RGBA64LE, GST_VIDEO_FORMAT_RGBA64_LE},
  {AV_PIX_FMT_GRAY8, GST_VIDEO_FORMAT_GRAY8}, {AV_PIX_FMT_GRAY10LE, GST_VIDEO_FORMAT_GRAY10_LE16},
  {AV_PIX_FMT_GRAY16LE, GST_VIDEO_FORMAT_GRAY16_LE},
};

typedef struct {
  GstVideoDecoder parent;
  gint n_threads;
  GstVideoCodecState *input_state;
  AVCodecContext *avctx;
  AVPacket *pkt;
  AVFrame *avf;
  gint out_w, out_h, out_pixfmt, out_csp;
  gboolean out_interlaced, zero_copy;
  /* Theora: a packet of 0 bytes means "show the last picture again" */
  GQueue repeats;               /* GstVideoCodecFrame, waiting for the pictures before them */
  GstBuffer *last;
  GByteArray *xiph;             /* headers that arrive in the stream instead of the caps, packed as extradata */
  gint n_xiph;
} FfDec;

typedef struct { GstVideoDecoderClass parent; const Codec *codec; } FfDecClass;

#define FFDEC(o) ((FfDec *) (o))
#define CODEC(o) (((FfDecClass *) G_OBJECT_GET_CLASS (o))->codec)

enum { PROP_0, PROP_N_THREADS };
static GstVideoDecoderClass *parent_class;

static void
close_codec (FfDec * self)
{
  avcodec_free_context (&self->avctx);
  self->out_w = self->out_h = self->out_pixfmt = self->out_csp = -1;
  self->out_interlaced = FALSE;
}

static unsigned
codec_tag (const GstStructure * st)
{
  const gchar *name = gst_structure_get_name (st);
  if (gst_structure_has_name (st, "video/x-prores")) {
    const gchar *v = gst_structure_get_string (st, "variant");
    if (!v)
      v = gst_structure_get_string (st, "format");
    if (!v)
      return 0;
    static const struct { const char *variant, *tag; } tags[] = { {"standard", "apcn"}, {"lt", "apcs"}, {"hq", "apch"},
      {"proxy", "apco"}, {"4444", "ap4h"}, {"4444xq", "ap4x"} };
    for (guint i = 0; i < G_N_ELEMENTS (tags); i++)
      if (!strcmp (v, tags[i].variant))
        return GST_READ_UINT32_LE (tags[i].tag);
    return 0;
  }
  if (gst_structure_has_name (st, "video/x-speedhq")) {
    const gchar *v = gst_structure_get_string (st, "variant");
    return v && strlen (v) == 4 ? GST_READ_UINT32_LE (v) : 0;
  }
  if (gst_structure_has_name (st, "video/x-wmv")) {
    const gchar *f = gst_structure_get_string (st, "format");
    return f && strlen (f) == 4 ? GST_READ_UINT32_LE (f) : 0;
  }
  if (g_str_has_prefix (name, "video/x-gst-fourcc-") && strlen (name) == 23)
    return GST_READ_UINT32_LE (name + 19);
  gint fcc_int = 0;
  if (gst_structure_get_int (st, "fourcc", &fcc_int))
    return (unsigned) (guint32) fcc_int;
  const gchar *fcc_str = gst_structure_get_string (st, "fourcc");
  if (fcc_str && strlen (fcc_str) == 4)
    return GST_READ_UINT32_LE (fcc_str);
  return 0;
}

/* GStreamer's demuxers do not pass on Ut Video's setup data. All it holds that matters is the number of slices, and only
 * the right number makes the sizes in a picture add up to the packet's size. Returns the size of `out` in use, 0: none fits.
 * shortcut: the interlaced flag is only in the setup data, so such files need a demuxer that passes it on. */
static gsize
utvideo_setup (guint32 tag, const guint8 * d, gsize n, guint8 out[16])
{
  const guint planes = tag >> 16 == GST_MAKE_FOURCC ('R', 'A', 0, 0) ? 4 : 3;
  memset (out, 0, 16);
  if ((tag & 0xffff) == GST_MAKE_FOURCC ('U', 'Q', 0, 0))
    return 8;                   /* the slices are in every picture */
  if ((tag & 0xffff) == GST_MAKE_FOURCC ('U', 'M', 0, 0)) {
    guint64 table = n < 12 ? 0 : 12 + (guint64) GST_READ_UINT32_LE (d + 4);     /* then two sizes for each slice */
    guint64 slices = table && table < n ? (n - table) / (8 * planes) : 0;
    if (slices < 1 || slices > 256 || table + slices * 8 * planes != n)
      return 0;
    out[8] = 2;
    out[9] = (guint8) (slices - 1);
    return 16;
  }
  for (guint slices = 1; slices <= 256; slices++) {
    guint64 pos = 0;
    for (guint p = 0; p < planes; p++) {
      pos += 256 + 4 * slices;
      if (pos > n)
        break;
      pos += GST_READ_UINT32_LE (d + pos - 4);
    }
    if (pos + 4 == n) {
      out[8] = 4;
      out[12] = 1;
      out[15] = (guint8) (slices - 1);
      return 16;
    }
  }
  return 0;
}

static gboolean
open_codec (FfDec * self, const guint8 * extra, gsize size)
{
  close_codec (self);
  const GstVideoInfo *vi = &self->input_state->info;
  const AVCodec *c = avcodec_find_decoder (CODEC (self)->id);
  AVCodecContext *x = c ? avcodec_alloc_context3 (c) : NULL;
  if (!x) {
    GST_ELEMENT_ERROR (self, LIBRARY, INIT, ("this FFmpeg has no %s decoder", CODEC (self)->title), (NULL));
    return FALSE;
  }
  self->avctx = x;
  if (size) {
    x->extradata = av_mallocz (size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!x->extradata)
      return FALSE;
    memcpy (x->extradata, extra, size);
    x->extradata_size = (int) size;
  }
  x->width = vi->width;
  x->height = vi->height;
  const GstStructure *in_st = gst_caps_get_structure (self->input_state->caps, 0);
  x->codec_tag = codec_tag (in_st);
  gint bpp = 0;
  if (gst_structure_get_int (in_st, "bpp", &bpp) && bpp > 0)
    x->bits_per_coded_sample = bpp;
  x->thread_count = self->n_threads > 0 ? self->n_threads : CLAMP ((gint) g_get_num_processors (), 1, 16);
  x->max_pixels = 32 << 20;     /* the size comes from the file */
  x->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
  x->flags |= AV_CODEC_FLAG_UNALIGNED;
  int r = avcodec_open2 (x, c, NULL);
  if (r < 0) {
    GST_ELEMENT_ERROR (self, LIBRARY, INIT, ("could not open FFmpeg's %s decoder", CODEC (self)->title), ("%s", av_err2str (r)));
    close_codec (self);
    return FALSE;
  }
  return TRUE;
}

static void
xiph_add (FfDec * self, const guint8 * d, gsize n)
{
  guint8 len[2] = { (guint8) (n >> 8), (guint8) n };
  g_byte_array_append (self->xiph, len, 2);
  g_byte_array_append (self->xiph, d, (guint) n);
  self->n_xiph++;
}

static void
xiph_reset (FfDec * self)
{
  g_byte_array_set_size (self->xiph, 0);
  self->n_xiph = 0;
}

static gboolean
f_start (GstVideoDecoder * dec)
{
  FfDec *self = FFDEC (dec);
  self->pkt = av_packet_alloc ();
  self->avf = av_frame_alloc ();
  self->xiph = g_byte_array_new ();
  return self->pkt && self->avf;
}

static void
drop_repeats (FfDec * self)
{
  GstVideoCodecFrame *f;
  while ((f = g_queue_pop_head (&self->repeats)))
    gst_video_decoder_release_frame (GST_VIDEO_DECODER (self), f);
  gst_clear_buffer (&self->last);
}

static gboolean
f_stop (GstVideoDecoder * dec)
{
  FfDec *self = FFDEC (dec);
  drop_repeats (self);
  close_codec (self);
  av_packet_free (&self->pkt);
  av_frame_free (&self->avf);
  g_clear_pointer (&self->xiph, g_byte_array_unref);
  self->n_xiph = 0;
  g_clear_pointer (&self->input_state, gst_video_codec_state_unref);
  return TRUE;
}

static gboolean
f_flush (GstVideoDecoder * dec)
{
  FfDec *self = FFDEC (dec);
  drop_repeats (self);
  if (self->avctx)
    avcodec_flush_buffers (self->avctx);
  return TRUE;
}

static GstFlowReturn f_drain (GstVideoDecoder * dec);

static gboolean
f_set_format (GstVideoDecoder * dec, GstVideoCodecState * state)
{
  FfDec *self = FFDEC (dec);
  f_drain (dec);                /* the old codec still holds pictures */
  g_clear_pointer (&self->input_state, gst_video_codec_state_unref);
  self->input_state = gst_video_codec_state_ref (state);
  xiph_reset (self);
  if (CODEC (self)->id == AV_CODEC_ID_THEORA) {
    const GValue *sh = gst_structure_get_value (gst_caps_get_structure (state->caps, 0), "streamheader");
    for (guint i = 0; sh && GST_VALUE_HOLDS_ARRAY (sh) && i < MIN (gst_value_array_get_size (sh), 3); i++) {
      GstMapInfo mi;
      GstBuffer *b = gst_value_get_buffer (gst_value_array_get_value (sh, i));
      if (b && gst_buffer_map (b, &mi, GST_MAP_READ)) {
        if (mi.size <= G_MAXUINT16)
          xiph_add (self, mi.data, mi.size);
        gst_buffer_unmap (b, &mi);
      }
    }
    if (self->n_xiph == 3)
      return open_codec (self, self->xiph->data, self->xiph->len);
    xiph_reset (self);
    if (!state->codec_data) {
      close_codec (self);       /* the headers come in the stream */
      return TRUE;
    }
  }
  GstMapInfo mi;
  if (state->codec_data && gst_buffer_map (state->codec_data, &mi, GST_MAP_READ)) {
    gboolean ok = open_codec (self, mi.data, mi.size);
    gst_buffer_unmap (state->codec_data, &mi);
    return ok;
  }
  if (CODEC (self)->id == AV_CODEC_ID_UTVIDEO) {
    close_codec (self);         /* opened with what the first packet says */
    return TRUE;
  }
  return open_codec (self, NULL, 0);
}

static gboolean
is_ycocg (const AVFrame * f)
{
  return f->colorspace == AVCOL_SPC_YCOCG &&
      (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVA420P ||
       f->format == AV_PIX_FMT_YUV444P || f->format == AV_PIX_FMT_YUVA444P);
}

static GstVideoFormat
converted_format (const AVFrame * f)
{
  if (f->format == AV_PIX_FMT_RGB48LE || f->format == AV_PIX_FMT_XYZ12LE ||
      f->format == AV_PIX_FMT_YA16LE || f->format == AV_PIX_FMT_GBRAP16LE)
    return GST_VIDEO_FORMAT_RGBA64_LE;
  if (f->format == AV_PIX_FMT_YA8 || is_ycocg (f))
    return GST_VIDEO_FORMAT_RGBA;
  return GST_VIDEO_FORMAT_UNKNOWN;
}

static void
set_colour (GstVideoInfo * vi, const AVFrame * f, gboolean has_in_colorimetry)
{
  GstVideoColorimetry *c = &vi->colorimetry;
  if (converted_format (f) != GST_VIDEO_FORMAT_UNKNOWN) {
    c->range = GST_VIDEO_COLOR_RANGE_0_255;
    c->matrix = GST_VIDEO_COLOR_MATRIX_RGB;
    return;
  }
  if (!has_in_colorimetry) {
    if (f->color_range == AVCOL_RANGE_JPEG)
      c->range = GST_VIDEO_COLOR_RANGE_0_255;
    else if (f->color_range == AVCOL_RANGE_MPEG)
      c->range = GST_VIDEO_COLOR_RANGE_16_235;
    if (f->colorspace != AVCOL_SPC_UNSPECIFIED && f->colorspace != AVCOL_SPC_RESERVED) {
      if (GST_VIDEO_INFO_IS_YUV (vi) && f->colorspace == AVCOL_SPC_RGB)
        c->matrix = GST_VIDEO_COLOR_MATRIX_BT601;
      else
        c->matrix = gst_video_color_matrix_from_iso (f->colorspace);
    }
    if (f->color_trc != AVCOL_TRC_UNSPECIFIED && f->color_trc != AVCOL_TRC_RESERVED)
      c->transfer = gst_video_transfer_function_from_iso (f->color_trc);
    if (f->color_primaries != AVCOL_PRI_UNSPECIFIED && f->color_primaries != AVCOL_PRI_RESERVED)
      c->primaries = gst_video_color_primaries_from_iso (f->color_primaries);
  }
  if (vi->chroma_site == GST_VIDEO_CHROMA_SITE_UNKNOWN) {
    if (f->chroma_location == AVCHROMA_LOC_LEFT)
      vi->chroma_site = GST_VIDEO_CHROMA_SITE_MPEG2;
    else if (f->chroma_location == AVCHROMA_LOC_CENTER)
      vi->chroma_site = GST_VIDEO_CHROMA_SITE_JPEG;
    else if (f->chroma_location == AVCHROMA_LOC_TOPLEFT)
      vi->chroma_site = GST_VIDEO_CHROMA_SITE_COSITED;
  }
}

static gboolean
negotiate (FfDec * self, const AVFrame * f)
{
  GstVideoDecoder *dec = GST_VIDEO_DECODER (self);
  /* A stream not declared interlaced that shows an interlaced picture becomes "mixed", with flags on each buffer. */
  gboolean declared = GST_VIDEO_INFO_IS_INTERLACED (&self->input_state->info);
  gboolean lace = declared || self->out_interlaced ||
      (CODEC (self)->id != AV_CODEC_ID_VVC && (f->flags & AV_FRAME_FLAG_INTERLACED));
  if (f->width == self->out_w && f->height == self->out_h && f->format == self->out_pixfmt &&
      f->colorspace == self->out_csp && lace == self->out_interlaced)
    return TRUE;
  GstVideoFormat fmt = converted_format (f);
  if (fmt == GST_VIDEO_FORMAT_UNKNOWN)
    for (guint i = 0; i < G_N_ELEMENTS (formats); i++)
      if ((int) formats[i].av == f->format)
        fmt = formats[i].gst;
  if (fmt == GST_VIDEO_FORMAT_UNKNOWN) {
    GST_ELEMENT_ERROR (self, STREAM, FORMAT, ("no GStreamer format for FFmpeg's %s", av_get_pix_fmt_name (f->format)), (NULL));
    return FALSE;
  }
  GstVideoCodecState *st = gst_video_decoder_set_output_state (dec, fmt, (guint) f->width, (guint) f->height, self->input_state);
  if (!st)                      /* GStreamer refuses the size */
    return FALSE;
  const GstStructure *in_st = gst_caps_get_structure (self->input_state->caps, 0);
  set_colour (&st->info, f, gst_structure_has_field (in_st, "colorimetry"));
  if (lace && !declared)
    st->info.interlace_mode = GST_VIDEO_INTERLACE_MODE_MIXED;
  if (f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0 && st->info.par_n == st->info.par_d) {
    st->info.par_n = f->sample_aspect_ratio.num;
    st->info.par_d = f->sample_aspect_ratio.den;
  }
  if (st->info.fps_n > 0) {
    gint held = (self->avctx->active_thread_type & FF_THREAD_FRAME ? self->avctx->thread_count - 1 : 0) + self->avctx->has_b_frames;
    GstClockTime t = gst_util_uint64_scale (held * GST_SECOND, st->info.fps_d, st->info.fps_n);
    gst_video_decoder_set_latency (dec, t, t);
  }
  gst_video_codec_state_unref (st);
  if (!gst_video_decoder_negotiate (dec))
    return FALSE;
  self->out_w = f->width;
  self->out_h = f->height;
  self->out_pixfmt = f->format;
  self->out_csp = f->colorspace;
  self->out_interlaced = lace;
  return TRUE;
}

static void
free_ref (gpointer f)
{
  av_frame_free ((AVFrame **) & f);
}

/* The picture itself as a GstBuffer, or NULL when it cannot be described that way. */
static GstBuffer *
wrap_picture (FfDec * self, const AVFrame * f)
{
  GstVideoFormat fmt = GST_VIDEO_FORMAT_UNKNOWN;
  GstVideoCodecState *st = gst_video_decoder_get_output_state (GST_VIDEO_DECODER (self));
  fmt = GST_VIDEO_INFO_FORMAT (&st->info);
  gst_video_codec_state_unref (st);
  const AVPixFmtDescriptor *d = av_pix_fmt_desc_get (f->format);
  int np = av_pix_fmt_count_planes (f->format);
  gsize off[GST_VIDEO_MAX_PLANES] = { 0 }, at = 0;
  gint str[GST_VIDEO_MAX_PLANES] = { 0 };
  for (int p = 0; p < np; p++)
    if (!f->data[p] || f->linesize[p] <= 0)
      return NULL;
  GstBuffer *b = gst_buffer_new ();
  for (int p = 0; p < np; p++) {
    int h = p == 1 || p == 2 ? AV_CEIL_RSHIFT (f->height, d->log2_chroma_h) : f->height;
    const AVBufferRef *r = av_frame_get_plane_buffer (f, p);
    /* a cropped picture starts inside its buffer */
    gsize n = MIN ((gsize) h * f->linesize[p], (gsize) (r->data + r->size - f->data[p]));
    AVFrame *ref = av_frame_clone (f);
    if (!ref) {
      gst_buffer_unref (b);
      return NULL;
    }
    off[p] = at;
    str[p] = f->linesize[p];
    at += n;
    gst_buffer_append_memory (b, gst_memory_new_wrapped (GST_MEMORY_FLAG_READONLY, ref->data[p], n, 0, n, ref, free_ref));
  }
  gst_buffer_add_video_meta_full (b, GST_VIDEO_FRAME_FLAG_NONE, fmt, (guint) f->width, (guint) f->height, (guint) np, off, str);
  return b;
}

/* Cinema DCP: 12-bit CIE XYZ with gamma 2.6, at the top of 16 bits, to Rec.709 RGB with gamma 2.2 (as FFmpeg's swscale). */
static int32_t xyz_lin[4096];   /* 20 bits: 16 would merge the darkest steps */
static uint16_t rgb_dark[65536], rgb_gamma[65536];      /* by the low 16 bits (the darkest 1/16), by the high 16 */

static inline uint16_t
xyz_gamma (int64_t v)
{
  v = CLAMP (v, 0, 0xFFFFF);
  return v < 65536 ? rgb_dark[v] : rgb_gamma[v >> 4];
}

static void
init_xyz_luts (void)
{
  static gsize once = 0;
  if (g_once_init_enter (&once)) {
    for (int i = 0; i < 4096; i++)
      xyz_lin[i] = (int32_t) lround (pow (i / 4095.0, 2.6) * 0xFFFFF);
    for (int i = 0; i < 65536; i++) {
      rgb_dark[i] = (uint16_t) lround (pow (i / (double) 0xFFFFF, 1.0 / 2.2) * 65535.0);
      rgb_gamma[i] = (uint16_t) lround (pow (i / 65535.0, 1.0 / 2.2) * 65535.0);
    }
    g_once_init_leave (&once, 1);
  }
}

static void
convert_rgb48_to_rgba64 (uint8_t * dst, int ds, const uint8_t * src, int ss, int w, int h)
{
  for (int y = 0; y < h; y++) {
    const uint16_t *s = (const uint16_t *) (src + (gsize) y * ss);
    uint16_t *d = (uint16_t *) (dst + (gsize) y * ds);
    for (int x = 0; x < w; x++) {
      d[0] = s[0];
      d[1] = s[1];
      d[2] = s[2];
      d[3] = 0xFFFF;
      s += 3;
      d += 4;
    }
  }
}

static void
convert_xyz12_to_rgba64 (uint8_t * dst, int ds, const uint8_t * src, int ss, int w, int h)
{
  init_xyz_luts ();
  for (int y = 0; y < h; y++) {
    const uint16_t *s = (const uint16_t *) (src + (gsize) y * ss);
    uint16_t *d = (uint16_t *) (dst + (gsize) y * ds);
    for (int x = 0; x < w; x++, s += 3, d += 4) {
      const int64_t X = xyz_lin[s[0] >> 4], Y = xyz_lin[s[1] >> 4], Z = xyz_lin[s[2] >> 4];
      /* XYZ to Rec.709, times 16384 */
      const int64_t r = (53092 * X - 25185 * Y - 8167 * Z + 8192) >> 14;
      const int64_t g = (-15881 * X + 30737 * Y + 681 * Z + 8192) >> 14;
      const int64_t b = (912 * X - 3343 * Y + 17322 * Z + 8192) >> 14;
      d[0] = xyz_gamma (r);
      d[1] = xyz_gamma (g);
      d[2] = xyz_gamma (b);
      d[3] = 0xFFFF;
    }
  }
}

static void
convert_ya8_to_rgba (uint8_t * dst, int ds, const uint8_t * src, int ss, int w, int h)
{
  for (int y = 0; y < h; y++) {
    const uint8_t *s = src + (gsize) y * ss;
    uint8_t *d = dst + (gsize) y * ds;
    for (int x = 0; x < w; x++, s += 2, d += 4) {
      d[0] = d[1] = d[2] = s[0];
      d[3] = s[1];
    }
  }
}

static void
convert_ya16_to_rgba64 (uint8_t * dst, int ds, const uint8_t * src, int ss, int w, int h)
{
  for (int y = 0; y < h; y++) {
    const uint16_t *s = (const uint16_t *) (src + (gsize) y * ss);
    uint16_t *d = (uint16_t *) (dst + (gsize) y * ds);
    for (int x = 0; x < w; x++, s += 2, d += 4) {
      d[0] = d[1] = d[2] = s[0];
      d[3] = s[1];
    }
  }
}

static void
convert_gbrap16_to_rgba64 (uint8_t * dst, int ds, const AVFrame * f)
{
  for (int y = 0; y < f->height; y++) {
    const uint16_t *gp = (const uint16_t *) (f->data[0] + (gsize) y * f->linesize[0]);
    const uint16_t *bp = (const uint16_t *) (f->data[1] + (gsize) y * f->linesize[1]);
    const uint16_t *rp = (const uint16_t *) (f->data[2] + (gsize) y * f->linesize[2]);
    const uint16_t *ap = (const uint16_t *) (f->data[3] + (gsize) y * f->linesize[3]);
    uint16_t *d = (uint16_t *) (dst + (gsize) y * ds);
    for (int x = 0; x < f->width; x++, d += 4) {
      d[0] = rp[x];
      d[1] = gp[x];
      d[2] = bp[x];
      d[3] = ap[x];
    }
  }
}

static void
convert_ycocg_to_rgba (uint8_t * dst, int ds, const AVFrame * f)
{
  gboolean sub = f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVA420P;
  gboolean has_a = f->format == AV_PIX_FMT_YUVA420P || f->format == AV_PIX_FMT_YUVA444P;
  for (int y = 0; y < f->height; y++) {
    const uint8_t *yp = f->data[0] + (gsize) y * f->linesize[0];
    const uint8_t *up = f->data[1] + (gsize) (sub ? y >> 1 : y) * f->linesize[1];
    const uint8_t *vp = f->data[2] + (gsize) (sub ? y >> 1 : y) * f->linesize[2];
    const uint8_t *ap = has_a ? f->data[3] + (gsize) y * f->linesize[3] : NULL;
    uint8_t *d = dst + (gsize) y * ds;
    for (int x = 0; x < f->width; x++, d += 4) {
      int cx = sub ? x >> 1 : x;
      int Y = yp[x], cg = (int) up[cx] - 128, co = (int) vp[cx] - 128, t = Y - cg;
      d[0] = (uint8_t) CLAMP (t + co, 0, 255);
      d[1] = (uint8_t) CLAMP (Y + cg, 0, 255);
      d[2] = (uint8_t) CLAMP (t - co, 0, 255);
      d[3] = ap ? ap[x] : 255;
    }
  }
}

static GstFlowReturn
copy_picture (FfDec * self, const AVFrame * f, GstVideoCodecFrame * frame)
{
  GstVideoDecoder *dec = GST_VIDEO_DECODER (self);
  GstFlowReturn ret = gst_video_decoder_allocate_output_frame (dec, frame);
  if (ret != GST_FLOW_OK)
    return ret;
  GstVideoCodecState *st = gst_video_decoder_get_output_state (dec);
  GstVideoFrame vf;
  gboolean ok = gst_video_frame_map (&vf, &st->info, frame->output_buffer, GST_MAP_WRITE);
  gst_video_codec_state_unref (st);
  if (!ok)
    return GST_FLOW_ERROR;
  if (f->format == AV_PIX_FMT_RGB48LE) {
    convert_rgb48_to_rgba64 (GST_VIDEO_FRAME_PLANE_DATA (&vf, 0), GST_VIDEO_FRAME_PLANE_STRIDE (&vf, 0),
        f->data[0], f->linesize[0], f->width, f->height);
  } else if (f->format == AV_PIX_FMT_XYZ12LE) {
    convert_xyz12_to_rgba64 (GST_VIDEO_FRAME_PLANE_DATA (&vf, 0), GST_VIDEO_FRAME_PLANE_STRIDE (&vf, 0),
        f->data[0], f->linesize[0], f->width, f->height);
  } else if (f->format == AV_PIX_FMT_YA8) {
    convert_ya8_to_rgba (GST_VIDEO_FRAME_PLANE_DATA (&vf, 0), GST_VIDEO_FRAME_PLANE_STRIDE (&vf, 0),
        f->data[0], f->linesize[0], f->width, f->height);
  } else if (f->format == AV_PIX_FMT_YA16LE) {
    convert_ya16_to_rgba64 (GST_VIDEO_FRAME_PLANE_DATA (&vf, 0), GST_VIDEO_FRAME_PLANE_STRIDE (&vf, 0),
        f->data[0], f->linesize[0], f->width, f->height);
  } else if (f->format == AV_PIX_FMT_GBRAP16LE) {
    convert_gbrap16_to_rgba64 (GST_VIDEO_FRAME_PLANE_DATA (&vf, 0), GST_VIDEO_FRAME_PLANE_STRIDE (&vf, 0), f);
  } else if (is_ycocg (f)) {
    convert_ycocg_to_rgba (GST_VIDEO_FRAME_PLANE_DATA (&vf, 0), GST_VIDEO_FRAME_PLANE_STRIDE (&vf, 0), f);
  } else {
    uint8_t *dst[4] = { 0 };
    int ds[4] = { 0 };
    for (guint p = 0; p < GST_VIDEO_FRAME_N_PLANES (&vf); p++) {
      dst[p] = GST_VIDEO_FRAME_PLANE_DATA (&vf, p);
      ds[p] = GST_VIDEO_FRAME_PLANE_STRIDE (&vf, p);
    }
    av_image_copy (dst, ds, (const uint8_t **) f->data, f->linesize, f->format, f->width, f->height);
  }
  gst_video_frame_unmap (&vf);
  return GST_FLOW_OK;
}

/* Send the waiting "same picture again" frames that come before frame number `before`. */
static GstFlowReturn
finish_repeats (FfDec * self, guint32 before)
{
  GstVideoDecoder *dec = GST_VIDEO_DECODER (self);
  GstFlowReturn ret = GST_FLOW_OK;
  GstVideoCodecFrame *f;
  while (ret == GST_FLOW_OK && (f = g_queue_peek_head (&self->repeats)) && f->system_frame_number < before) {
    g_queue_pop_head (&self->repeats);
    if (self->last) {
      f->output_buffer = gst_buffer_copy (self->last);
      ret = gst_video_decoder_finish_frame (dec, f);
    } else
      ret = gst_video_decoder_drop_frame (dec, f);
  }
  return ret;
}

/* Packets without a picture (VP8's hidden reference frames, AVI N-VOPs, damaged data) leave their frame behind: let it
 * go once a later picture is out. Compare packet numbers rather than PTS because remuxed/ASF files can store decode-order
 * PTS or omit PTS altogether. */
static void
release_passed (FfDec * self, const GstVideoCodecFrame * out, const AVFrame * avf)
{
  GstVideoDecoder *dec = GST_VIDEO_DECODER (self);
  enum AVCodecID id = CODEC (self)->id;
  gboolean mpeg_b = id == AV_CODEC_ID_MPEG2VIDEO || id == AV_CODEC_ID_MPEG4;
  if (mpeg_b && avf->pict_type == AV_PICTURE_TYPE_B)
    return;
  guint32 win = CODEC (self)->reorders && !mpeg_b ? (guint32) (32 + self->avctx->thread_count) : 0;
  if (out->system_frame_number <= win)
    return;
  guint32 cutoff = out->system_frame_number - win;
  GList *all = gst_video_decoder_get_frames (dec);
  for (GList * l = all; l; l = l->next) {
    GstVideoCodecFrame *f = l->data;
    if (f != out && f->system_frame_number < cutoff)
      gst_video_decoder_release_frame (dec, f);
    else
      gst_video_codec_frame_unref (f);
  }
  g_list_free (all);
}

static GstFlowReturn
output_picture (FfDec * self)
{
  GstVideoDecoder *dec = GST_VIDEO_DECODER (self);
  AVFrame *f = self->avf;
  GstVideoCodecFrame *frame = gst_video_decoder_get_frame (dec, (int) f->pts);
  if (!frame)
    return GST_FLOW_OK;
  GstFlowReturn ret = finish_repeats (self, frame->system_frame_number);
  if (ret == GST_FLOW_OK && !negotiate (self, f))
    ret = GST_FLOW_NOT_NEGOTIATED;
  if (ret == GST_FLOW_OK) {
    release_passed (self, frame, f);
    if (self->zero_copy && converted_format (f) == GST_VIDEO_FORMAT_UNKNOWN)
      frame->output_buffer = wrap_picture (self, f);
    if (!frame->output_buffer)
      ret = copy_picture (self, f, frame);
  }
  if (ret != GST_FLOW_OK) {
    gst_video_decoder_release_frame (dec, frame);
    return ret;
  }
  if (self->out_interlaced && (f->flags & AV_FRAME_FLAG_INTERLACED))
    GST_BUFFER_FLAG_SET (frame->output_buffer, GST_VIDEO_BUFFER_FLAG_INTERLACED);
  /* also on progressive frames of film shown at 30 fps, where it says which field is repeated */
  if (self->out_interlaced && (f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST))
    GST_BUFFER_FLAG_SET (frame->output_buffer, GST_VIDEO_BUFFER_FLAG_TFF);
  if (self->out_interlaced && f->repeat_pict)
    GST_BUFFER_FLAG_SET (frame->output_buffer, GST_VIDEO_BUFFER_FLAG_RFF);
  if (CODEC (self)->id == AV_CODEC_ID_THEORA)
    gst_buffer_replace (&self->last, frame->output_buffer);
  return gst_video_decoder_finish_frame (dec, frame);
}

static GstFlowReturn
receive_pictures (FfDec * self)
{
  for (;;) {
    int r = avcodec_receive_frame (self->avctx, self->avf);
    if (r == AVERROR (EAGAIN) || r == AVERROR_EOF)
      return GST_FLOW_OK;
    GstFlowReturn ret = GST_FLOW_OK;
    if (r < 0)
      GST_VIDEO_DECODER_ERROR (self, 1, STREAM, DECODE, ("could not decode a picture"), ("%s", av_err2str (r)), ret);
    else {
      ret = output_picture (self);
      av_frame_unref (self->avf);
    }
    if (ret != GST_FLOW_OK)
      return ret;
  }
}

static GstFlowReturn
f_handle_frame (GstVideoDecoder * dec, GstVideoCodecFrame * frame)
{
  FfDec *self = FFDEC (dec);
  GstMapInfo mi;
  if (!gst_buffer_map (frame->input_buffer, &mi, GST_MAP_READ)) {
    gst_video_decoder_release_frame (dec, frame);
    return GST_FLOW_ERROR;
  }
  if (CODEC (self)->id == AV_CODEC_ID_THEORA && mi.size && (mi.data[0] & 0x80)) {
    /* A header packet. oggdemux sends them in the caps too, and then the codec is open already. */
    if (!self->avctx && mi.data[0] == 0x80 + self->n_xiph && mi.size <= G_MAXUINT16)
      xiph_add (self, mi.data, mi.size);
    gst_buffer_unmap (frame->input_buffer, &mi);
    gst_video_decoder_release_frame (dec, frame);
    return self->avctx || self->n_xiph < 3 || open_codec (self, self->xiph->data, self->xiph->len) ? GST_FLOW_OK : GST_FLOW_ERROR;
  }
  if (!self->avctx && CODEC (self)->id == AV_CODEC_ID_UTVIDEO) {
    guint8 setup[16];
    gsize n = utvideo_setup (codec_tag (gst_caps_get_structure (self->input_state->caps, 0)), mi.data, mi.size, setup);
    if (!n) {
      gst_buffer_unmap (frame->input_buffer, &mi);
      gst_video_decoder_release_frame (dec, frame);
      GstFlowReturn err = GST_FLOW_OK;
      GST_VIDEO_DECODER_ERROR (self, 1, STREAM, DECODE, ("could not determine Ut Video slice count"), (NULL), err);
      return err;
    }
    if (!open_codec (self, setup, n)) {
      gst_buffer_unmap (frame->input_buffer, &mi);
      gst_video_decoder_release_frame (dec, frame);
      return GST_FLOW_ERROR;
    }
  }
  if (!self->avctx || !mi.size) {
    gboolean repeat = self->avctx && CODEC (self)->id == AV_CODEC_ID_THEORA;
    gst_buffer_unmap (frame->input_buffer, &mi);
    if (!repeat)
      return gst_video_decoder_drop_frame (dec, frame);
    g_queue_push_tail (&self->repeats, frame);
    return GST_FLOW_OK;
  }
  int r = av_new_packet (self->pkt, (int) mi.size);
  if (r == 0)
    memcpy (self->pkt->data, mi.data, mi.size);
  gst_buffer_unmap (frame->input_buffer, &mi);
  if (r < 0) {
    gst_video_decoder_release_frame (dec, frame);
    return GST_FLOW_ERROR;
  }
  /* Free the compressed bytes now so damaged streams without a keyframe cannot pile up input memory. */
  GstBuffer *meta_only = gst_buffer_new ();
  gst_buffer_copy_into (meta_only, frame->input_buffer, GST_BUFFER_COPY_METADATA, 0, 0);
  gst_buffer_replace (&frame->input_buffer, meta_only);
  gst_buffer_unref (meta_only);
  self->pkt->pts = frame->system_frame_number;
  if (GST_VIDEO_CODEC_FRAME_IS_SYNC_POINT (frame))
    self->pkt->flags |= AV_PKT_FLAG_KEY;
  gst_video_codec_frame_unref (frame);  /* the base class keeps it until its picture is out */
  GstFlowReturn ret = GST_FLOW_OK;
  while ((r = avcodec_send_packet (self->avctx, self->pkt)) == AVERROR (EAGAIN) && ret == GST_FLOW_OK)
    ret = receive_pictures (self);
  av_packet_unref (self->pkt);
  if (ret != GST_FLOW_OK)
    return ret;
  if (r < 0) {
    GST_VIDEO_DECODER_ERROR (self, 1, STREAM, DECODE, ("could not decode a frame"), ("%s", av_err2str (r)), ret);
    if (ret != GST_FLOW_OK)
      return ret;
  }
  return receive_pictures (self);
}

static GstFlowReturn
f_drain (GstVideoDecoder * dec)
{
  FfDec *self = FFDEC (dec);
  if (!self->avctx)
    return GST_FLOW_OK;
  avcodec_send_packet (self->avctx, NULL);
  GstFlowReturn ret = receive_pictures (self);
  if (ret == GST_FLOW_OK)
    ret = finish_repeats (self, G_MAXUINT32);
  avcodec_flush_buffers (self->avctx);
  return ret;
}

static gboolean
f_decide_allocation (GstVideoDecoder * dec, GstQuery * q)
{
  FFDEC (dec)->zero_copy = gst_query_find_allocation_meta (q, GST_VIDEO_META_API_TYPE, NULL);
  cutepi_align_query (q);
  return parent_class->decide_allocation (dec, q);
}

static void
f_set_property (GObject * o, guint id, const GValue * v, GParamSpec * ps)
{
  if (id == PROP_N_THREADS) FFDEC (o)->n_threads = g_value_get_int (v);
  else G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
f_get_property (GObject * o, guint id, GValue * v, GParamSpec * ps)
{
  if (id == PROP_N_THREADS) g_value_set_int (v, FFDEC (o)->n_threads);
  else G_OBJECT_WARN_INVALID_PROPERTY_ID (o, id, ps);
}

static void
f_class_init (gpointer k, gpointer data)
{
  const Codec *c = data;
  GObjectClass *ok = k;
  GstElementClass *ek = k;
  GstVideoDecoderClass *dk = k;
  parent_class = g_type_class_peek_parent (k);
  ((FfDecClass *) k)->codec = c;
  ok->set_property = f_set_property;
  ok->get_property = f_get_property;
  g_object_class_install_property (ok, PROP_N_THREADS, g_param_spec_int ("n-threads", "Threads",
          "decoding threads (0: one per CPU core)", 0, 64, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  GstCaps *in = gst_caps_from_string (c->caps), *out = gst_caps_new_empty_simple ("video/x-raw");
  GValue list = G_VALUE_INIT, s = G_VALUE_INIT;
  g_value_init (&list, GST_TYPE_LIST);
  g_value_init (&s, G_TYPE_STRING);
  for (guint i = 0; i < G_N_ELEMENTS (formats); i++) {
    g_value_set_static_string (&s, gst_video_format_to_string (formats[i].gst));
    gst_value_list_append_value (&list, &s);
  }
  gst_caps_set_value (out, "format", &list);
  g_value_unset (&list);
  g_value_unset (&s);
  gst_element_class_add_pad_template (ek, gst_pad_template_new ("sink", GST_PAD_SINK, GST_PAD_ALWAYS, in));
  gst_element_class_add_pad_template (ek, gst_pad_template_new ("src", GST_PAD_SRC, GST_PAD_ALWAYS, out));
  gst_caps_unref (in);
  gst_caps_unref (out);
  gchar *name = g_strdup_printf ("CuTePi %s decoder (FFmpeg, no frame copy)", c->title);
  gst_element_class_set_metadata (ek, name, "Codec/Decoder/Video",
      "Decodes with libavcodec on every core and passes its pictures on without copying them", "CuTePi");
  g_free (name);
  dk->start = f_start;
  dk->stop = f_stop;
  dk->flush = f_flush;
  dk->set_format = f_set_format;
  dk->decide_allocation = f_decide_allocation;
  dk->handle_frame = f_handle_frame;
  dk->drain = f_drain;
  dk->finish = f_drain;
}

static void
f_init (GTypeInstance * o, gpointer k)
{
  FfDec *self = FFDEC (o);
  g_queue_init (&self->repeats);
  self->out_w = self->out_h = self->out_pixfmt = -1;
  gst_video_decoder_set_packetized (GST_VIDEO_DECODER (o), TRUE);
}

int
cutepi_ffdec_register (GstPlugin * plugin, int rank)
{
  GST_DEBUG_CATEGORY_INIT (ffdec_debug, "cutepiffdec", 0, "FFmpeg decoders without a frame copy");
  gboolean ok = TRUE;
  for (guint i = 0; i < G_N_ELEMENTS (codecs); i++) {
    if (!avcodec_find_decoder (codecs[i].id))
      continue;
    GTypeInfo ti = { sizeof (FfDecClass), NULL, NULL, f_class_init, NULL, &codecs[i], sizeof (FfDec), 0, f_init, NULL };
    gchar *name = g_strconcat ("CutepiFf-", codecs[i].element, NULL);
    ok &= gst_element_register (plugin, codecs[i].element, (guint) rank,
        g_type_register_static (GST_TYPE_VIDEO_DECODER, name, &ti, 0));
    g_free (name);
  }
  return ok;
}

#ifdef STANDALONE_PLUGIN
#ifndef PACKAGE
#define PACKAGE "cutepiffdec"
#endif
static gboolean
plugin_init (GstPlugin * p)
{
  return cutepi_ffdec_register (p, GST_RANK_PRIMARY + 1);
}
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, cutepiffdec, "FFmpeg decoders without a frame copy",
    plugin_init, "1.0", "LGPL", "raspberry-pi-video-codec-performance",
    "https://github.com/DrEVILish/raspberry-pi-video-codec-performance")
#endif
