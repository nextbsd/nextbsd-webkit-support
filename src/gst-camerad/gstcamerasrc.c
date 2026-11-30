/*
 * camerasrc: a NextBSD camera as video, from camerad (nextbsd/nextbsd#657),
 * and cameradeviceprovider, which lists camerad's cameras as GStreamer
 * devices (class Video/Source) as they are plugged in and out. WebKit takes
 * its cameras from those devices for getUserMedia.
 *
 * camerad owns the cameras; this talks to it through libCameraClient. A
 * camera runs one mode (format, size, frame interval) at a time: the caps
 * this element negotiates pick the mode it opens, and if another program
 * already runs the camera in some other mode, the element offers only that
 * one (or, with a libCameraClient that can't tell, fails as busy). YUYV
 * comes as video/x-raw,format=YUY2, MJPEG as image/jpeg.
 *
 * Frames arrive in a shared buffer of a few slots per stream; each is copied
 * into a buffer of its own and its slot handed straight back, so camerad
 * never runs out. They are stamped with the pipeline clock's time of the
 * moment camerad got them.
 *
 *   gst-launch-1.0 camerasrc num-buffers=1 ! videoconvert ! pngenc ! filesink location=c.png
 *   gst-launch-1.0 camerasrc ! image/jpeg,width=1280,height=720 ! jpegdec ! autovideosink
 *
 * Properties: camera-id (camerad's id; 0: the first camera), device-name
 * (read only: the camera's name).
 *
 * A camerad connection is not thread safe, so the element's (used by the
 * streaming thread and by caps queries) is locked, and the device provider
 * has one of its own on its own thread.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef PACKAGE
#define PACKAGE "gst-camerad"
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <gst/gst.h>
#include <gst/base/gstpushsrc.h>
#include <gst/video/video.h>

#include <CameraClient/CameraClient.h>

GST_DEBUG_CATEGORY_STATIC (gst_camera_src_debug);
#define GST_CAT_DEFAULT gst_camera_src_debug

/* ---- formats and modes ----------------------------------------------- */

static const struct
{
  guint32 fourcc;
  const gchar *media;
  const gchar *format;          /* video/x-raw's format; NULL for others */
} camera_formats[] = {
  {CAMERA_FORMAT_YUYV, "video/x-raw", "YUY2"},
  {CAMERA_FORMAT_UYVY, "video/x-raw", "UYVY"},
  {CAMERA_FORMAT_NV12, "video/x-raw", "NV12"},
  {CAMERA_FORMAT_GREY, "video/x-raw", "GRAY8"},
  {CAMERA_FORMAT_MJPEG, "image/jpeg", NULL},
};

#define CAMERA_SRC_CAPS \
  GST_VIDEO_CAPS_MAKE ("{ YUY2, UYVY, NV12, GRAY8 }") "; " \
  "image/jpeg, width = " GST_VIDEO_SIZE_RANGE ", height = " \
  GST_VIDEO_SIZE_RANGE ", framerate = " GST_VIDEO_FPS_RANGE

static gint
format_index (guint32 fourcc)
{
  guint i;

  for (i = 0; i < G_N_ELEMENTS (camera_formats); i++)
    if (camera_formats[i].fourcc == fourcc)
      return i;
  return -1;
}

/* A frame interval (100 ns units) as a frame rate, to a thousandth of a
 * frame a second: 333333 is 30/1, 1333333 is 15/2. */
static void
interval_to_fraction (guint32 interval, gint * n, gint * d)
{
  guint64 milli;
  guint64 a, b, t;

  if (interval == 0) {
    *n = 0;
    *d = 1;
    return;
  }
  milli = (G_GUINT64_CONSTANT (10000000000) + interval / 2) / interval;
  a = milli;
  b = 1000;
  while (b) {
    t = a % b;
    a = b;
    b = t;
  }
  *n = (gint) (milli / a);
  *d = (gint) (1000 / a);
}

static guint32
fraction_to_interval (gint n, gint d)
{
  if (n <= 0 || d <= 0)
    return 0;
  return (guint32) ((G_GUINT64_CONSTANT (10000000) * d + n / 2) / n);
}

/* The mode's frame rates as a caps value, fastest first. */
static void
format_framerates (const camera_format_t * f, const camera_mode_t * only,
    GValue * out)
{
  GValue v = G_VALUE_INIT;
  guint i, count = 0;
  gint n, d, last_n = -1, last_d = -1;

  g_value_init (&v, GST_TYPE_FRACTION);
  if (only && only->interval) {
    interval_to_fraction (only->interval, &n, &d);
    g_value_init (out, GST_TYPE_FRACTION);
    gst_value_set_fraction (out, n, d);
    g_value_unset (&v);
    return;
  }
  if (f->interval_count == 0) {
    interval_to_fraction (f->default_interval, &n, &d);
    if (n == 0) {
      g_value_init (out, GST_TYPE_FRACTION_RANGE);
      gst_value_set_fraction_range_full (out, 0, 1, G_MAXINT, 1);
    } else {
      g_value_init (out, GST_TYPE_FRACTION);
      gst_value_set_fraction (out, n, d);
    }
    g_value_unset (&v);
    return;
  }
  g_value_init (out, GST_TYPE_LIST);
  for (i = 0; i < f->interval_count && i < CAMERA_MAX_INTERVALS; i++) {
    interval_to_fraction (f->intervals[i], &n, &d);
    if (n == 0 || (n == last_n && d == last_d))
      continue;
    gst_value_set_fraction (&v, n, d);
    gst_value_list_append_value (out, &v);
    last_n = n;
    last_d = d;
    count++;
  }
  if (count == 1) {
    /* One rate: a plain fraction, which every user reads. */
    GValue one = G_VALUE_INIT;

    g_value_init (&one, GST_TYPE_FRACTION);
    g_value_copy (gst_value_list_get_value (out, 0), &one);
    g_value_unset (out);
    *out = one;
  }
  g_value_unset (&v);
}

static GstStructure *
format_structure (const camera_format_t * f, const camera_mode_t * only)
{
  gint fi = format_index (f->format);
  GstStructure *s;
  GValue rates = G_VALUE_INIT;

  if (fi < 0)
    return NULL;
  s = gst_structure_new_empty (camera_formats[fi].media);
  if (camera_formats[fi].format)
    gst_structure_set (s, "format", G_TYPE_STRING, camera_formats[fi].format,
        NULL);
  gst_structure_set (s, "width", G_TYPE_INT, (gint) f->width,
      "height", G_TYPE_INT, (gint) f->height,
      "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL);
  format_framerates (f, only, &rates);
  gst_structure_take_value (s, "framerate", &rates);
  return s;
}

/* A mode's shortest frame interval: its fastest rate. */
static guint32
fastest_interval (const camera_format_t * f)
{
  guint32 best = f->default_interval;
  guint i;

  for (i = 0; i < f->interval_count && i < CAMERA_MAX_INTERVALS; i++)
    if (f->intervals[i] && (!best || f->intervals[i] < best))
      best = f->intervals[i];
  return best ? best : G_MAXUINT32;
}

/* Which of two modes comes first in the caps: sizes in the order camerad
 * first lists them, and of each size the fastest mode first, raw before
 * JPEG at the same rate. WebKit takes the first mode of a size it wants,
 * so 1280x720 is the camera's 30 fps MJPEG, not its 5 fps YUYV. */
static gint
mode_cmp (const camera_info_t * info, size_t a, size_t b)
{
  const camera_format_t *fa = &info->formats[a], *fb = &info->formats[b];
  size_t i, ga = a, gb = b;
  guint32 ia, ib;
  gboolean ra, rb;

  for (i = 0; i < a; i++)
    if (info->formats[i].width == fa->width
        && info->formats[i].height == fa->height) {
      ga = i;
      break;
    }
  for (i = 0; i < b; i++)
    if (info->formats[i].width == fb->width
        && info->formats[i].height == fb->height) {
      gb = i;
      break;
    }
  if (ga != gb)
    return ga < gb ? -1 : 1;
  ia = fastest_interval (fa);
  ib = fastest_interval (fb);
  if (ia != ib)
    return ia < ib ? -1 : 1;
  ra = fa->format != CAMERA_FORMAT_MJPEG;
  rb = fb->format != CAMERA_FORMAT_MJPEG;
  if (ra != rb)
    return ra ? -1 : 1;
  return a < b ? -1 : (a > b ? 1 : 0);
}

/* A camera's modes as caps (see mode_cmp); just `only` if it's set. */
static GstCaps *
camera_caps (const camera_info_t * info, const camera_mode_t * only)
{
  GstCaps *caps = gst_caps_new_empty ();
  size_t *order, i, j, t;

  order = g_new (size_t, info->format_count ? info->format_count : 1);
  for (i = 0; i < info->format_count; i++) {
    order[i] = i;
    for (j = i; j > 0 && mode_cmp (info, order[j - 1], order[j]) > 0; j--) {
      t = order[j];
      order[j] = order[j - 1];
      order[j - 1] = t;
    }
  }
  for (i = 0; i < info->format_count; i++) {
    const camera_format_t *f = &info->formats[order[i]];
    GstStructure *s;

    if (only && (f->format != only->format || f->width != only->width
            || f->height != only->height))
      continue;
    s = format_structure (f, only);
    if (s)
      gst_caps_append_structure (caps, s);
  }
  g_free (order);
  return caps;
}

/* The mode fixed caps ask for. FALSE if the camera has no such mode. */
static gboolean
caps_to_mode (const camera_info_t * info, GstCaps * caps, camera_mode_t * mode)
{
  GstStructure *s;
  const gchar *format;
  gint w, h, n = 0, d = 1;
  guint32 fourcc = 0, want, best = 0, diff, best_diff = G_MAXUINT32;
  guint i, j;

  if (!caps || gst_caps_is_empty (caps) || !gst_caps_is_fixed (caps))
    return FALSE;
  s = gst_caps_get_structure (caps, 0);
  format = gst_structure_get_string (s, "format");
  for (i = 0; i < G_N_ELEMENTS (camera_formats); i++) {
    if (!gst_structure_has_name (s, camera_formats[i].media))
      continue;
    if (camera_formats[i].format && g_strcmp0 (format,
            camera_formats[i].format))
      continue;
    fourcc = camera_formats[i].fourcc;
    break;
  }
  if (!fourcc || !gst_structure_get_int (s, "width", &w)
      || !gst_structure_get_int (s, "height", &h))
    return FALSE;
  gst_structure_get_fraction (s, "framerate", &n, &d);
  want = fraction_to_interval (n, d);

  for (i = 0; i < info->format_count; i++) {
    const camera_format_t *f = &info->formats[i];

    if (f->format != fourcc || (gint) f->width != w || (gint) f->height != h)
      continue;
    mode->format = fourcc;
    mode->width = f->width;
    mode->height = f->height;
    /* The camera's interval nearest the rate asked for (the caps' rates
     * are rounded). */
    if (want == 0 || f->interval_count == 0)
      best = f->default_interval;
    for (j = 0; want && j < f->interval_count; j++) {
      diff = f->intervals[j] > want ? f->intervals[j] - want
          : want - f->intervals[j];
      if (diff < best_diff) {
        best_diff = diff;
        best = f->intervals[j];
      }
    }
    mode->interval = best;
    return TRUE;
  }
  return FALSE;
}

/* The highest frame rate a caps value allows, as a double. */
static gdouble
max_framerate (const GValue * v)
{
  gdouble r = 0, x;
  guint i;

  if (!v)
    return 0;
  if (GST_VALUE_HOLDS_FRACTION (v)) {
    gst_util_fraction_to_double (gst_value_get_fraction_numerator (v),
        gst_value_get_fraction_denominator (v), &r);
  } else if (GST_VALUE_HOLDS_FRACTION_RANGE (v)) {
    r = max_framerate (gst_value_get_fraction_range_max (v));
  } else if (GST_VALUE_HOLDS_LIST (v)) {
    for (i = 0; i < gst_value_list_get_size (v); i++) {
      x = max_framerate (gst_value_list_get_value (v, i));
      if (x > r)
        r = x;
    }
  }
  return r;
}

/* ---- camerasrc ------------------------------------------------------- */

#define GST_TYPE_CAMERA_SRC (gst_camera_src_get_type ())
G_DECLARE_FINAL_TYPE (GstCameraSrc, gst_camera_src, GST, CAMERA_SRC,
    GstPushSrc)

struct _GstCameraSrc
{
  GstPushSrc parent;

  /* property */
  guint camera_id;

  /* lock: the connection and everything below */
  GMutex lock;
  camera_connection_t *conn;
  guint32 cam;                  /* the camera we use */
  gchar *cam_name;
  guint32 stream;
  camera_mode_t mode;           /* the stream's */
  gboolean running, ended;
  gint error;                   /* why it ended: an errno, 0 = closed */
  GstBuffer *pending;           /* the newest frame, copied */
  guint64 pending_ts;           /* its CLOCK_MONOTONIC arrival */
  guint64 pending_seq;
  GstClockTime duration;
  guint64 dropped;

  gint flushing;                /* atomic */
};

enum
{
  PROP_0,
  PROP_CAMERA_ID,
  PROP_DEVICE_NAME,
};

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
    GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS (CAMERA_SRC_CAPS));

G_DEFINE_TYPE (GstCameraSrc, gst_camera_src, GST_TYPE_PUSH_SRC);

static gboolean
same_mode (const camera_mode_t * a, const camera_mode_t * b)
{
  return a->format == b->format && a->width == b->width
      && a->height == b->height && a->interval == b->interval;
}

/* Called with the lock held, from camera_dispatch(). */
static void
on_event (camera_connection_t * conn, const camera_event_t * ev, void *ctx)
{
  GstCameraSrc *self = ctx;

  switch (ev->type) {
    case CAMERA_EVENT_STREAM:
      if (ev->stream.stream != self->stream || !self->stream)
        break;
      GST_DEBUG_OBJECT (self, "stream %u state %d error %d", ev->stream.stream,
          ev->stream.state, ev->stream.error);
      switch (ev->stream.state) {
        case CAMERA_STREAM_RUNNING:
          self->running = TRUE;
          if (ev->stream.mode.format)
            self->mode = ev->stream.mode;
          break;
        case CAMERA_STREAM_STOPPED:
          self->ended = TRUE;
          self->error = ev->stream.error;
          break;
        case CAMERA_STREAM_DENIED:
          self->ended = TRUE;
          self->error = EPERM;
          break;
        default:
          break;
      }
      break;
    case CAMERA_EVENT_FRAME:{
      const camera_frame_t *f = &ev->frame;
      const void *data;
      GstBuffer *buf;

      if (f->stream != self->stream || !self->stream) {
        camera_frame_release (conn, f);
        break;
      }
      self->dropped += f->dropped;
      if (f->dropped)
        GST_DEBUG_OBJECT (self, "camerad dropped %u frames", f->dropped);
      if (f->format != self->mode.format || f->width != self->mode.width
          || f->height != self->mode.height) {
        GST_WARNING_OBJECT (self, "frame %ux%u isn't in the stream's mode",
            f->width, f->height);
        camera_frame_release (conn, f);
        break;
      }
      data = camera_frame_data (conn, f);
      if (data && f->size) {
        buf = gst_buffer_new_allocate (NULL, f->size, NULL);
        gst_buffer_fill (buf, 0, data, f->size);
        if (self->pending) {
          /* Only the newest frame matters: a late one is dropped. */
          self->dropped++;
          gst_buffer_unref (self->pending);
        }
        self->pending = buf;
        self->pending_ts = f->timestamp_ns;
        self->pending_seq = f->sequence;
      }
      camera_frame_release (conn, f);
      break;
    }
    default:
      break;
  }
}

static gboolean
gst_camera_src_start (GstBaseSrc * bsrc)
{
  GstCameraSrc *self = GST_CAMERA_SRC (bsrc);
  const camera_info_t *info;
  const gchar *name = g_get_prgname ();
  gint err;

  g_mutex_lock (&self->lock);
  self->conn = camera_connect (name ? name : "camerasrc", 0);
  if (!self->conn) {
    err = errno;
    g_mutex_unlock (&self->lock);
    if (err == ENOENT)
      GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
          ("The camera service isn't running."), ("camera_connect: %s",
              g_strerror (err)));
    else
      GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
          ("Couldn't reach the camera service."), ("camera_connect: %s",
              g_strerror (err)));
    return FALSE;
  }
  info = self->camera_id ? camera_find (self->conn, self->camera_id)
      : camera_at (self->conn, 0);
  if (!info) {
    camera_disconnect (self->conn);
    self->conn = NULL;
    g_mutex_unlock (&self->lock);
    if (self->camera_id)
      GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
          ("Camera %u isn't connected.", self->camera_id), (NULL));
    else
      GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
          ("No camera is connected."), (NULL));
    return FALSE;
  }
  self->cam = info->id;
  g_free (self->cam_name);
  self->cam_name = g_strdup (info->name);
  self->stream = 0;
  self->running = self->ended = FALSE;
  self->error = 0;
  self->duration = GST_CLOCK_TIME_NONE;
  self->dropped = 0;
  memset (&self->mode, 0, sizeof (self->mode));
  GST_INFO_OBJECT (self, "camera %u: %s (%zu modes)", info->id, info->name,
      info->format_count);
  g_mutex_unlock (&self->lock);
  g_atomic_int_set (&self->flushing, FALSE);
  return TRUE;
}

static gboolean
gst_camera_src_stop (GstBaseSrc * bsrc)
{
  GstCameraSrc *self = GST_CAMERA_SRC (bsrc);

  g_mutex_lock (&self->lock);
  if (self->conn) {
    if (self->stream && !self->ended)
      camera_close (self->conn, self->stream);
    camera_disconnect (self->conn);
    self->conn = NULL;
  }
  if (self->dropped)
    GST_INFO_OBJECT (self, "%" G_GUINT64_FORMAT " frames dropped",
        self->dropped);
  self->stream = 0;
  gst_clear_buffer (&self->pending);
  g_mutex_unlock (&self->lock);
  return TRUE;
}

static gboolean
gst_camera_src_unlock (GstBaseSrc * bsrc)
{
  g_atomic_int_set (&GST_CAMERA_SRC (bsrc)->flushing, TRUE);
  return TRUE;
}

static gboolean
gst_camera_src_unlock_stop (GstBaseSrc * bsrc)
{
  g_atomic_int_set (&GST_CAMERA_SRC (bsrc)->flushing, FALSE);
  return TRUE;
}

/* Until it's started the caps are the template's; then the camera's modes,
 * or only the one it runs in for some other program. */
static GstCaps *
gst_camera_src_get_caps (GstBaseSrc * bsrc, GstCaps * filter)
{
  GstCameraSrc *self = GST_CAMERA_SRC (bsrc);
  const camera_info_t *info = NULL;
  GstCaps *caps = NULL;

  g_mutex_lock (&self->lock);
  if (self->conn) {
    if (!self->stream)
      (void) camera_dispatch (self->conn, on_event, self);
    info = camera_find (self->conn, self->cam);
  }
  if (info) {
#ifdef HAVE_CAMERA_RUNNING_MODE
    camera_mode_t run;

    if (!self->stream && camera_running_mode (self->conn, self->cam,
            &run) == 1) {
      GST_INFO_OBJECT (self, "the camera runs %" GST_FOURCC_FORMAT
          " %ux%u for another program", GST_FOURCC_ARGS (run.format),
          run.width, run.height);
      caps = camera_caps (info, &run);
    }
#endif
    if (!caps)
      caps = camera_caps (info, NULL);
  }
  g_mutex_unlock (&self->lock);
  if (!caps)
    caps = gst_pad_get_pad_template_caps (GST_BASE_SRC_PAD (bsrc));
  if (filter) {
    GstCaps *tmp = gst_caps_intersect_full (filter, caps,
        GST_CAPS_INTERSECT_FIRST);
    gst_caps_unref (caps);
    caps = tmp;
  }
  return caps;
}

/* Of what downstream allows, the fastest mode, raw video before JPEG at the
 * same rate, and otherwise the first (see mode_cmp). */
static GstCaps *
gst_camera_src_fixate (GstBaseSrc * bsrc, GstCaps * caps)
{
  guint i, best = 0;
  gdouble best_score = -1, score;
  GstStructure *s;

  for (i = 0; i < gst_caps_get_size (caps); i++) {
    s = gst_caps_get_structure (caps, i);
    score = max_framerate (gst_structure_get_value (s, "framerate")) * 2
        + (gst_structure_has_name (s, "video/x-raw") ? 1 : 0);
    if (score > best_score) {
      best_score = score;
      best = i;
    }
  }
  caps = gst_caps_make_writable (caps);
  if (best > 0) {
    s = gst_structure_copy (gst_caps_get_structure (caps, best));
    gst_caps_unref (caps);
    caps = gst_caps_new_full (s, NULL);
  } else
    caps = gst_caps_truncate (caps);
  s = gst_caps_get_structure (caps, 0);
  gst_structure_fixate_field_nearest_fraction (s, "framerate", G_MAXINT, 1);
  return GST_BASE_SRC_CLASS (gst_camera_src_parent_class)->fixate (bsrc, caps);
}

/* The caps pick the mode: (re)open the stream in it. */
static gboolean
gst_camera_src_set_caps (GstBaseSrc * bsrc, GstCaps * caps)
{
  GstCameraSrc *self = GST_CAMERA_SRC (bsrc);
  const camera_info_t *info;
  camera_mode_t mode = { 0 };
  guint32 stream;
  gint err = 0, n, d;
  char f[5];

  g_mutex_lock (&self->lock);
  info = self->conn ? camera_find (self->conn, self->cam) : NULL;
  if (!info || !caps_to_mode (info, caps, &mode)) {
    g_mutex_unlock (&self->lock);
    GST_WARNING_OBJECT (self, "the camera has no mode for %" GST_PTR_FORMAT,
        caps);
    return FALSE;
  }
  if (self->stream && !self->ended && same_mode (&mode, &self->mode)) {
    g_mutex_unlock (&self->lock);
    return TRUE;
  }
  if (self->stream) {
    if (!self->ended)
      camera_close (self->conn, self->stream);
    self->stream = 0;
    gst_clear_buffer (&self->pending);
  }
#ifdef HAVE_CAMERA_RUNNING_MODE
  {
    camera_mode_t run;

    /* Running in this mode for someone else: at exactly its rate, which
     * the caps' rounded one may only nearly match (within 1%). */
    (void) camera_dispatch (self->conn, on_event, self);
    if (camera_running_mode (self->conn, self->cam, &run) == 1
        && run.format == mode.format && run.width == mode.width
        && run.height == mode.height
        && (guint64) ABS ((gint64) run.interval - (gint64) mode.interval)
        * 100 < run.interval)
      mode.interval = run.interval;
  }
#endif
  stream = camera_open (self->conn, self->cam, &mode);
  if (!stream)
    err = errno;
  else {
    self->stream = stream;
    self->mode = mode;
    self->running = self->ended = FALSE;
    self->error = 0;
    interval_to_fraction (mode.interval, &n, &d);
    self->duration = n ? gst_util_uint64_scale_int (GST_SECOND, d, n)
        : GST_CLOCK_TIME_NONE;
  }
  g_mutex_unlock (&self->lock);

  if (!stream) {
    if (err == EBUSY)
      GST_ELEMENT_ERROR (self, RESOURCE, BUSY,
          ("The camera is in use in another mode."),
          ("camera_open %s %ux%u: %s", camera_format_name (mode.format, f),
              mode.width, mode.height, g_strerror (err)));
    else if (err == EPERM)
      GST_ELEMENT_ERROR (self, RESOURCE, NOT_AUTHORIZED,
          ("Using the camera was not allowed."), (NULL));
    else
      GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
          ("Couldn't start the camera."), ("camera_open %s %ux%u: %s",
              camera_format_name (mode.format, f), mode.width, mode.height,
              g_strerror (err)));
    return FALSE;
  }
  GST_INFO_OBJECT (self, "stream %u: %s %ux%u, interval %u", stream,
      camera_format_name (mode.format, f), mode.width, mode.height,
      mode.interval);
  return TRUE;
}

static gboolean
gst_camera_src_query (GstBaseSrc * bsrc, GstQuery * query)
{
  GstCameraSrc *self = GST_CAMERA_SRC (bsrc);

  if (GST_QUERY_TYPE (query) == GST_QUERY_LATENCY) {
    GstClockTime d;

    g_mutex_lock (&self->lock);
    d = self->stream ? self->duration : GST_CLOCK_TIME_NONE;
    g_mutex_unlock (&self->lock);
    if (!GST_CLOCK_TIME_IS_VALID (d))
      return FALSE;
    /* A frame is stamped when it arrived, and may wait a frame or so. */
    gst_query_set_latency (query, TRUE, d, d * 4);
    return TRUE;
  }
  return GST_BASE_SRC_CLASS (gst_camera_src_parent_class)->query (bsrc,
      query);
}

static guint64
monotonic_ns (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (guint64) ts.tv_sec * GST_SECOND + ts.tv_nsec;
}

static GstFlowReturn
gst_camera_src_create (GstPushSrc * psrc, GstBuffer ** outbuf)
{
  GstCameraSrc *self = GST_CAMERA_SRC (psrc);
  GstBuffer *buf = NULL;
  guint64 arrived = 0, seq = 0;
  GstClockTime duration = GST_CLOCK_TIME_NONE;
  GstClock *clock;
  gint err, r;

  for (;;) {
    struct pollfd pfd = { -1, POLLIN, 0 };

    g_mutex_lock (&self->lock);
    if (self->pending) {
      buf = self->pending;
      self->pending = NULL;
      arrived = self->pending_ts;
      seq = self->pending_seq;
      duration = self->duration;
      g_mutex_unlock (&self->lock);
      break;
    }
    if (!self->conn || !self->stream) {
      g_mutex_unlock (&self->lock);
      return GST_FLOW_NOT_NEGOTIATED;
    }
    if (self->ended) {
      err = self->error;
      g_mutex_unlock (&self->lock);
      if (err == EPERM)
        GST_ELEMENT_ERROR (self, RESOURCE, NOT_AUTHORIZED,
            ("Using the camera was not allowed."), (NULL));
      else if (err == ENODEV)
        GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
            ("The camera was disconnected."), (NULL));
      else if (err == EBUSY)
        GST_ELEMENT_ERROR (self, RESOURCE, BUSY,
            ("The camera is in use in another mode."), (NULL));
      else if (err)
        GST_ELEMENT_ERROR (self, RESOURCE, READ,
            ("The camera stopped."), ("%s", g_strerror (err)));
      else
        return GST_FLOW_EOS;
      return GST_FLOW_ERROR;
    }
    pfd.fd = camera_connection_fd (self->conn);
    g_mutex_unlock (&self->lock);

    if (g_atomic_int_get (&self->flushing))
      return GST_FLOW_FLUSHING;
    /* Wake up now and then to notice a flush. */
    if (poll (&pfd, 1, 100) < 0 && errno != EINTR) {
      GST_ELEMENT_ERROR (self, RESOURCE, READ, (NULL), ("poll: %s",
              g_strerror (errno)));
      return GST_FLOW_ERROR;
    }
    if (!(pfd.revents & (POLLIN | POLLHUP | POLLERR)))
      continue;
    g_mutex_lock (&self->lock);
    r = camera_dispatch (self->conn, on_event, self);
    err = errno;
    g_mutex_unlock (&self->lock);
    if (r < 0) {
      GST_ELEMENT_ERROR (self, RESOURCE, READ,
          ("Lost the camera service."), ("camera_dispatch: %s",
              g_strerror (err)));
      return GST_FLOW_ERROR;
    }
  }

  /* camerad stamped the frame with CLOCK_MONOTONIC when it came in: that
   * moment on the pipeline's clock, as running time. */
  clock = gst_element_get_clock (GST_ELEMENT (self));
  if (clock) {
    GstClockTime now = gst_clock_get_time (clock);
    GstClockTime base = gst_element_get_base_time (GST_ELEMENT (self));
    guint64 mono = monotonic_ns ();
    guint64 age = mono > arrived ? mono - arrived : 0;
    GstClockTime at = now > age ? now - age : 0;

    gst_object_unref (clock);
    GST_BUFFER_PTS (buf) = at > base ? at - base : 0;
    GST_BUFFER_DTS (buf) = GST_CLOCK_TIME_NONE;
  }
  GST_BUFFER_DURATION (buf) = duration;
  GST_BUFFER_OFFSET (buf) = seq;
  GST_BUFFER_OFFSET_END (buf) = seq + 1;
  *outbuf = buf;
  return GST_FLOW_OK;
}

static void
gst_camera_src_set_property (GObject * object, guint id,
    const GValue * value, GParamSpec * pspec)
{
  GstCameraSrc *self = GST_CAMERA_SRC (object);

  switch (id) {
    case PROP_CAMERA_ID:
      self->camera_id = g_value_get_uint (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
  }
}

static void
gst_camera_src_get_property (GObject * object, guint id, GValue * value,
    GParamSpec * pspec)
{
  GstCameraSrc *self = GST_CAMERA_SRC (object);

  switch (id) {
    case PROP_CAMERA_ID:
      g_value_set_uint (value, self->camera_id);
      break;
    case PROP_DEVICE_NAME:
      g_mutex_lock (&self->lock);
      g_value_set_string (value, self->cam_name);
      g_mutex_unlock (&self->lock);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
  }
}

static void
gst_camera_src_finalize (GObject * object)
{
  GstCameraSrc *self = GST_CAMERA_SRC (object);

  g_free (self->cam_name);
  g_mutex_clear (&self->lock);
  G_OBJECT_CLASS (gst_camera_src_parent_class)->finalize (object);
}

static void
gst_camera_src_init (GstCameraSrc * self)
{
  g_mutex_init (&self->lock);
  self->duration = GST_CLOCK_TIME_NONE;
  gst_base_src_set_live (GST_BASE_SRC (self), TRUE);
  gst_base_src_set_format (GST_BASE_SRC (self), GST_FORMAT_TIME);
}

static void
gst_camera_src_class_init (GstCameraSrcClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
  GstBaseSrcClass *bsrc_class = GST_BASE_SRC_CLASS (klass);
  GstPushSrcClass *psrc_class = GST_PUSH_SRC_CLASS (klass);

  gobject_class->set_property = gst_camera_src_set_property;
  gobject_class->get_property = gst_camera_src_get_property;
  gobject_class->finalize = gst_camera_src_finalize;

  g_object_class_install_property (gobject_class, PROP_CAMERA_ID,
      g_param_spec_uint ("camera-id", "Camera ID",
          "camerad's id for the camera; 0 for the first camera", 0,
          G_MAXUINT32, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
          GST_PARAM_MUTABLE_READY));
  g_object_class_install_property (gobject_class, PROP_DEVICE_NAME,
      g_param_spec_string ("device-name", "Device name",
          "The camera's name", NULL,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  gst_element_class_set_static_metadata (element_class,
      "NextBSD camera source", "Source/Video",
      "A camera, from camerad", "The NextBSD Project");
  gst_element_class_add_static_pad_template (element_class, &src_template);

  bsrc_class->start = gst_camera_src_start;
  bsrc_class->stop = gst_camera_src_stop;
  bsrc_class->unlock = gst_camera_src_unlock;
  bsrc_class->unlock_stop = gst_camera_src_unlock_stop;
  bsrc_class->get_caps = gst_camera_src_get_caps;
  bsrc_class->fixate = gst_camera_src_fixate;
  bsrc_class->set_caps = gst_camera_src_set_caps;
  bsrc_class->query = gst_camera_src_query;
  psrc_class->create = gst_camera_src_create;

}

/* ---- cameradeviceprovider -------------------------------------------
 * One device per camera camerad has, whose element is a camerasrc for it,
 * class Video/Source: what WebKit (and GstDeviceMonitor users) list as
 * cameras. While monitoring, a thread of its own watches camerad (on its
 * own connection) and adds and removes devices as cameras come and go, or
 * all of them if camerad goes away, until it is back.
 */
#define GST_TYPE_CAMERAD_DEVICE (gst_camerad_device_get_type ())
G_DECLARE_FINAL_TYPE (GstCameradDevice, gst_camerad_device, GST,
    CAMERAD_DEVICE, GstDevice)

struct _GstCameradDevice
{
  GstDevice parent;
  guint camera_id;
};

G_DEFINE_TYPE (GstCameradDevice, gst_camerad_device, GST_TYPE_DEVICE);

static GstElement *
gst_camerad_device_create_element (GstDevice * device, const gchar * name)
{
  GstElement *e = gst_element_factory_make ("camerasrc", name);

  if (e)
    g_object_set (e, "camera-id", GST_CAMERAD_DEVICE (device)->camera_id,
        NULL);
  return e;
}

static gboolean
gst_camerad_device_reconfigure_element (GstDevice * device,
    GstElement * element)
{
  if (!GST_IS_CAMERA_SRC (element))
    return FALSE;
  g_object_set (element, "camera-id", GST_CAMERAD_DEVICE (device)->camera_id,
      NULL);
  return TRUE;
}

static void
gst_camerad_device_init (GstCameradDevice * self)
{
}

static void
gst_camerad_device_class_init (GstCameradDeviceClass * klass)
{
  GST_DEVICE_CLASS (klass)->create_element = gst_camerad_device_create_element;
  GST_DEVICE_CLASS (klass)->reconfigure_element =
      gst_camerad_device_reconfigure_element;
}

static GstDevice *
camerad_device_new (const camera_info_t * info)
{
  GstCaps *caps = camera_caps (info, NULL);
  gchar *vid = g_strdup_printf ("%04x", info->vendor_id);
  gchar *pid = g_strdup_printf ("%04x", info->product_id);
  GstStructure *props = gst_structure_new ("camerad-proplist",
      "device.api", G_TYPE_STRING, "camerad",
      "device.bus", G_TYPE_STRING, "usb",
      "device.bus_path", G_TYPE_STRING, info->location,
      "device.vendor.id", G_TYPE_STRING, vid,
      "device.vendor.name", G_TYPE_STRING, info->manufacturer,
      "device.product.id", G_TYPE_STRING, pid,
      "device.product.name", G_TYPE_STRING, info->name,
      "device.serial", G_TYPE_STRING, info->serial,
      "camerad.id", G_TYPE_UINT, info->id, NULL);
  GstCameradDevice *device = g_object_new (GST_TYPE_CAMERAD_DEVICE,
      "display-name", info->name,
      "device-class", "Video/Source",
      "caps", caps, "properties", props, NULL);

  device->camera_id = info->id;
  gst_caps_unref (caps);
  gst_structure_free (props);
  g_free (vid);
  g_free (pid);
  return GST_DEVICE (device);
}

#define GST_TYPE_CAMERAD_DEVICE_PROVIDER (gst_camerad_device_provider_get_type ())
G_DECLARE_FINAL_TYPE (GstCameradDeviceProvider, gst_camerad_device_provider,
    GST, CAMERAD_DEVICE_PROVIDER, GstDeviceProvider)

struct _GstCameradDeviceProvider
{
  GstDeviceProvider parent;

  GThread *thread;
  camera_connection_t *conn;    /* the thread's, once started */
  int wake[2];                  /* stop() writes, the thread wakes */
};

G_DEFINE_TYPE (GstCameradDeviceProvider, gst_camerad_device_provider,
    GST_TYPE_DEVICE_PROVIDER);

#define PROVIDER_NAME "cameradeviceprovider"
#define RECONNECT_MS 2000

static GList *
gst_camerad_device_provider_probe (GstDeviceProvider * provider)
{
  camera_connection_t *conn = camera_connect (PROVIDER_NAME, 0);
  GList *list = NULL;
  size_t i;

  if (!conn) {
    GST_INFO_OBJECT (provider, "camerad: %s", g_strerror (errno));
    return NULL;
  }
  for (i = 0; i < camera_count (conn); i++)
    list = g_list_append (list,
        gst_object_ref_sink (camerad_device_new (camera_at (conn, i))));
  camera_disconnect (conn);
  return list;
}

static GstDevice *
provider_find (GstDeviceProvider * provider, guint camera_id)
{
  GstDevice *found = NULL;
  GList *l;

  GST_OBJECT_LOCK (provider);
  for (l = provider->devices; l; l = l->next)
    if (GST_IS_CAMERAD_DEVICE (l->data)
        && GST_CAMERAD_DEVICE (l->data)->camera_id == camera_id) {
      found = gst_object_ref (l->data);
      break;
    }
  GST_OBJECT_UNLOCK (provider);
  return found;
}

static void
provider_add_all (GstDeviceProvider * provider, camera_connection_t * conn)
{
  size_t i;

  for (i = 0; i < camera_count (conn); i++) {
    const camera_info_t *info = camera_at (conn, i);
    GstDevice *old = provider_find (provider, info->id);

    if (old) {
      gst_object_unref (old);
      continue;
    }
    gst_device_provider_device_add (provider, camerad_device_new (info));
  }
}

static void
provider_remove_all (GstDeviceProvider * provider)
{
  GList *devices = NULL, *l;

  GST_OBJECT_LOCK (provider);
  for (l = provider->devices; l; l = l->next)
    devices = g_list_prepend (devices, gst_object_ref (l->data));
  GST_OBJECT_UNLOCK (provider);
  for (l = devices; l; l = l->next)
    gst_device_provider_device_remove (provider, l->data);
  g_list_free_full (devices, gst_object_unref);
}

static void
provider_event (camera_connection_t * conn, const camera_event_t * ev,
    void *ctx)
{
  GstDeviceProvider *provider = ctx;
  const camera_info_t *info;
  GstDevice *device;

  switch (ev->type) {
    case CAMERA_EVENT_ADDED:
      info = camera_find (conn, ev->camera_id);
      device = provider_find (provider, ev->camera_id);
      if (device)
        gst_object_unref (device);
      else if (info) {
        GST_INFO_OBJECT (provider, "camera %u added: %s", info->id,
            info->name);
        gst_device_provider_device_add (provider, camerad_device_new (info));
      }
      break;
    case CAMERA_EVENT_REMOVED:
      device = provider_find (provider, ev->camera_id);
      if (device) {
        GST_INFO_OBJECT (provider, "camera %u removed", ev->camera_id);
        gst_device_provider_device_remove (provider, device);
        gst_object_unref (device);
      }
      break;
    case CAMERA_EVENT_FRAME:
      camera_frame_release (conn, &ev->frame);
      break;
    default:
      break;
  }
}

static gpointer
provider_thread (gpointer data)
{
  GstCameradDeviceProvider *self = data;
  GstDeviceProvider *provider = GST_DEVICE_PROVIDER (self);
  struct pollfd pfd[2];
  char c;

  for (;;) {
    int n = 1, timeout = -1;

    pfd[0].fd = self->wake[0];
    pfd[0].events = POLLIN;
    pfd[0].revents = 0;
    if (self->conn) {
      pfd[1].fd = camera_connection_fd (self->conn);
      pfd[1].events = POLLIN;
      pfd[1].revents = 0;
      n = 2;
    } else
      timeout = RECONNECT_MS;
    if (poll (pfd, n, timeout) < 0 && errno != EINTR)
      break;
    if (pfd[0].revents) {
      (void) read (self->wake[0], &c, 1);
      break;
    }
    if (!self->conn) {
      self->conn = camera_connect (PROVIDER_NAME, 0);
      if (self->conn) {
        GST_INFO_OBJECT (self, "camerad is back");
        provider_add_all (provider, self->conn);
      }
      continue;
    }
    if (n == 2 && pfd[1].revents
        && camera_dispatch (self->conn, provider_event, self) < 0) {
      GST_INFO_OBJECT (self, "lost camerad: %s", g_strerror (errno));
      camera_disconnect (self->conn);
      self->conn = NULL;
      provider_remove_all (provider);
    }
  }
  return NULL;
}

static gboolean
gst_camerad_device_provider_start (GstDeviceProvider * provider)
{
  GstCameradDeviceProvider *self = GST_CAMERAD_DEVICE_PROVIDER (provider);
  int i;

  if (pipe (self->wake) < 0) {
    GST_ERROR_OBJECT (self, "pipe: %s", g_strerror (errno));
    return FALSE;
  }
  for (i = 0; i < 2; i++)
    (void) fcntl (self->wake[i], F_SETFD, FD_CLOEXEC);
  /* The cameras there now are devices before start() returns. */
  self->conn = camera_connect (PROVIDER_NAME, 0);
  if (self->conn)
    provider_add_all (provider, self->conn);
  else
    GST_INFO_OBJECT (self, "camerad: %s; trying again later",
        g_strerror (errno));
  self->thread = g_thread_new ("cameradeviceprovider", provider_thread, self);
  return TRUE;
}

static void
gst_camerad_device_provider_stop (GstDeviceProvider * provider)
{
  GstCameradDeviceProvider *self = GST_CAMERAD_DEVICE_PROVIDER (provider);

  if (self->thread) {
    (void) write (self->wake[1], "x", 1);
    g_thread_join (self->thread);
    self->thread = NULL;
  }
  if (self->conn) {
    camera_disconnect (self->conn);
    self->conn = NULL;
  }
  close (self->wake[0]);
  close (self->wake[1]);
  self->wake[0] = self->wake[1] = -1;
}

static void
gst_camerad_device_provider_init (GstCameradDeviceProvider * self)
{
  self->wake[0] = self->wake[1] = -1;
}

static void
gst_camerad_device_provider_class_init (GstCameradDeviceProviderClass * klass)
{
  GstDeviceProviderClass *dp_class = GST_DEVICE_PROVIDER_CLASS (klass);

  dp_class->probe = gst_camerad_device_provider_probe;
  dp_class->start = gst_camerad_device_provider_start;
  dp_class->stop = gst_camerad_device_provider_stop;
  gst_device_provider_class_set_static_metadata (dp_class,
      "NextBSD camera device provider", "Source/Video",
      "The cameras camerad has, as devices", "The NextBSD Project");
}

static gboolean
plugin_init (GstPlugin * plugin)
{
  GST_DEBUG_CATEGORY_INIT (gst_camera_src_debug, "camerasrc", 0,
      "NextBSD cameras, from camerad");
  return gst_element_register (plugin, "camerasrc", GST_RANK_PRIMARY,
      GST_TYPE_CAMERA_SRC)
      && gst_device_provider_register (plugin, "cameradeviceprovider",
      GST_RANK_PRIMARY, GST_TYPE_CAMERAD_DEVICE_PROVIDER);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, camerad,
    "NextBSD cameras, from camerad", plugin_init, "1.0", "BSD",
    "NextBSD", "https://www.nextbsd.org/")
