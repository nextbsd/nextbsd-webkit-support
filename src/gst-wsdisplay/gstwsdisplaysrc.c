/*
 * wsdisplaysrc: the NextBSD screen, or one window, as video, from
 * WindowServer's capture streams (ws_capture_start). For screen sharing
 * in WebKit (getDisplayMedia) and anything else that wants the screen in
 * GStreamer.
 *
 * WindowServer asks the user first (its consent agent), so the first
 * frame comes only once they allow it; if they refuse, the element posts
 * an error. Frames are XRGB8888, which is GStreamer's BGRx on a
 * little-endian machine; each is copied into a buffer of its own and the
 * capture buffer handed straight back, so WindowServer can fill it again.
 *
 *   gst-launch-1.0 wsdisplaysrc num-buffers=1 ! videoconvert ! pngenc ! filesink location=s.png
 *
 * Properties: window (0: the whole screen), show-cursor, width/height (0:
 * the source's size), max-fps (0: as fast as the screen changes).
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef PACKAGE
#define PACKAGE "gst-wsdisplay"
#endif

#include <errno.h>
#include <poll.h>
#include <string.h>

#include <gst/gst.h>
#include <gst/base/gstpushsrc.h>
#include <gst/video/video.h>

#include <WindowServer/WSClient.h>

GST_DEBUG_CATEGORY_STATIC (gst_ws_display_src_debug);
#define GST_CAT_DEFAULT gst_ws_display_src_debug

#define GST_TYPE_WS_DISPLAY_SRC (gst_ws_display_src_get_type ())
/* A capture buffer's size, from WS_EVENT_CAPTURE_BUFFER. */
typedef struct
{
  guint width, height;
} WsBufferInfo;

G_DECLARE_FINAL_TYPE (GstWsDisplaySrc, gst_ws_display_src, GST, WS_DISPLAY_SRC,
    GstPushSrc)

struct _GstWsDisplaySrc
{
  GstPushSrc parent;

  /* properties */
  guint window;
  gboolean show_cursor;
  guint out_width, out_height;
  guint max_fps;

  /* the stream */
  ws_connection_t *conn;
  guint32 stream;
  gboolean running, ended;
  gint error;                   /* errno from WS_EVENT_CAPTURE_STATE */
  GstBuffer *pending;           /* the newest frame, copied */
  guint width, height;          /* of the caps we set */
  guint frame_w, frame_h;       /* of the newest frame */
  GstClockTime first_ts;
  gboolean flushing;
  WsBufferInfo buffers[WS_CAPTURE_BUFFERS];
};

enum
{
  PROP_0,
  PROP_WINDOW,
  PROP_SHOW_CURSOR,
  PROP_WIDTH,
  PROP_HEIGHT,
  PROP_MAX_FPS,
};

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src",
    GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS (GST_VIDEO_CAPS_MAKE ("BGRx")));

G_DEFINE_TYPE (GstWsDisplaySrc, gst_ws_display_src, GST_TYPE_PUSH_SRC);

static void
on_event (ws_connection_t * conn, const ws_event_t * ev, void *ctx)
{
  GstWsDisplaySrc *self = ctx;

  switch (ev->hdr.type) {
    case WS_EVENT_CAPTURE_STATE:{
      const ws_event_capture_state_t *st = &ev->u.capture_state;
      if (st->stream != self->stream)
        break;
      GST_DEBUG_OBJECT (self, "stream %u state %u error %d", st->stream,
          st->state, st->error);
      if (st->state == WS_CAPTURE_RUNNING)
        self->running = TRUE;
      else if (st->state == WS_CAPTURE_DENIED
          || st->state == WS_CAPTURE_STOPPED) {
        self->ended = TRUE;
        self->error = st->state == WS_CAPTURE_DENIED ? EPERM : st->error;
      }
      break;
    }
    case WS_EVENT_CAPTURE_BUFFER:{
      const ws_event_capture_buffer_t *b = &ev->u.capture_buffer;
      if (b->stream == self->stream && b->index < G_N_ELEMENTS (self->buffers)) {
        self->buffers[b->index].width = b->width;
        self->buffers[b->index].height = b->height;
      }
      break;
    }
    case WS_EVENT_CAPTURE_FRAME:{
      const ws_event_capture_frame_t *f = &ev->u.capture_frame;
      const guint8 *src;
      guint32 stride;
      guint w, h, y;
      GstBuffer *buf;
      GstMapInfo map;

      if (f->stream != self->stream)
        break;
      src = ws_capture_frame_data (conn, f, &stride);
      w = f->index < G_N_ELEMENTS (self->buffers) ? self->buffers[f->index].width : 0;
      h = f->index < G_N_ELEMENTS (self->buffers) ? self->buffers[f->index].height : 0;
      if (src && w && h) {
        buf = gst_buffer_new_allocate (NULL, (gsize) w * h * 4, NULL);
        gst_buffer_map (buf, &map, GST_MAP_WRITE);
        for (y = 0; y < h; y++)
          memcpy (map.data + (gsize) y * w * 4, src + (gsize) y * stride,
              (gsize) w * 4);
        gst_buffer_unmap (buf, &map);
        /* Only the newest frame matters: a late one is dropped. */
        gst_clear_buffer (&self->pending);
        self->pending = buf;
        self->frame_w = w;
        self->frame_h = h;
      }
      ws_capture_release (conn, f);
      break;
    }
    default:
      break;
  }
}

static gboolean
gst_ws_display_src_start (GstBaseSrc * bsrc)
{
  GstWsDisplaySrc *self = GST_WS_DISPLAY_SRC (bsrc);
  uint32_t reply = 0, flags = 0;

  self->conn = ws_connect (g_get_prgname ()? g_get_prgname () : "wsdisplaysrc",
      0);
  if (!self->conn) {
    GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
        ("Couldn't connect to the window server."), ("ws_connect: %s",
            g_strerror (errno)));
    return FALSE;
  }
  if (self->show_cursor)
    flags |= WS_CAPTURE_CURSOR;
  /* FIXME: in a WebKit web process the prompt names WPEWebProcess. Naming
     the app (Browser) takes ws_capture_start_for, which only a connection
     that joined the app's (WS_CONNECT_JOIN, with its token) may use. */
  self->stream = ws_capture_start (self->conn, self->window, flags,
      self->out_width, self->out_height, self->max_fps, &reply);
  if (!self->stream) {
    GST_ELEMENT_ERROR (self, RESOURCE, OPEN_READ,
        ("The window server won't share the screen."), ("ws_capture_start: %s",
            g_strerror (errno)));
    ws_disconnect (self->conn);
    self->conn = NULL;
    return FALSE;
  }
  GST_INFO_OBJECT (self, "stream %u (reply flags 0x%x)", self->stream, reply);
  self->running = self->ended = FALSE;
  self->error = 0;
  self->width = self->height = 0;
  self->first_ts = GST_CLOCK_TIME_NONE;
  self->flushing = FALSE;
  /* ws_capture_start may have queued events: hand them over. */
  ws_dispatch (self->conn, on_event, self);
  return TRUE;
}

static gboolean
gst_ws_display_src_stop (GstBaseSrc * bsrc)
{
  GstWsDisplaySrc *self = GST_WS_DISPLAY_SRC (bsrc);

  if (self->conn) {
    if (self->stream && !self->ended)
      ws_capture_stop (self->conn, self->stream);
    ws_disconnect (self->conn);
    self->conn = NULL;
  }
  self->stream = 0;
  gst_clear_buffer (&self->pending);
  return TRUE;
}

static gboolean
gst_ws_display_src_unlock (GstBaseSrc * bsrc)
{
  GST_WS_DISPLAY_SRC (bsrc)->flushing = TRUE;
  return TRUE;
}

static gboolean
gst_ws_display_src_unlock_stop (GstBaseSrc * bsrc)
{
  GST_WS_DISPLAY_SRC (bsrc)->flushing = FALSE;
  return TRUE;
}

/* Until the size is known (the first frame), the caps stay open. */
static GstCaps *
gst_ws_display_src_get_caps (GstBaseSrc * bsrc, GstCaps * filter)
{
  GstWsDisplaySrc *self = GST_WS_DISPLAY_SRC (bsrc);
  GstCaps *caps;

  if (self->width && self->height)
    caps = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "BGRx",
        "width", G_TYPE_INT, self->width, "height", G_TYPE_INT, self->height,
        "framerate", GST_TYPE_FRACTION, 0, 1, NULL);
  else
    caps = gst_pad_get_pad_template_caps (GST_BASE_SRC_PAD (bsrc));
  if (filter) {
    GstCaps *tmp = gst_caps_intersect_full (filter, caps,
        GST_CAPS_INTERSECT_FIRST);
    gst_caps_unref (caps);
    caps = tmp;
  }
  return caps;
}

static GstFlowReturn
gst_ws_display_src_create (GstPushSrc * psrc, GstBuffer ** outbuf)
{
  GstWsDisplaySrc *self = GST_WS_DISPLAY_SRC (psrc);
  GstClock *clock;
  GstClockTime now;

  while (!self->pending) {
    struct pollfd pfd = { ws_connection_fd (self->conn), POLLIN, 0 };

    if (self->flushing)
      return GST_FLOW_FLUSHING;
    if (self->ended) {
      if (self->error == EPERM)
        GST_ELEMENT_ERROR (self, RESOURCE, NOT_AUTHORIZED,
            ("Sharing the screen was not allowed."), (NULL));
      else if (self->error)
        GST_ELEMENT_ERROR (self, RESOURCE, READ,
            ("Screen sharing stopped."), ("%s", g_strerror (self->error)));
      else
        return GST_FLOW_EOS;
      return GST_FLOW_ERROR;
    }
    /* Wake up now and then to notice a flush. */
    if (poll (&pfd, 1, 100) < 0 && errno != EINTR) {
      GST_ELEMENT_ERROR (self, RESOURCE, READ, (NULL), ("poll: %s",
              g_strerror (errno)));
      return GST_FLOW_ERROR;
    }
    if (ws_dispatch (self->conn, on_event, self) < 0) {
      GST_ELEMENT_ERROR (self, RESOURCE, READ,
          ("Lost the window server."), ("ws_dispatch: %s", g_strerror (errno)));
      return GST_FLOW_ERROR;
    }
  }

  if (self->frame_w != self->width || self->frame_h != self->height) {
    GstCaps *caps;

    self->width = self->frame_w;
    self->height = self->frame_h;
    caps = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "BGRx",
        "width", G_TYPE_INT, self->width, "height", G_TYPE_INT, self->height,
        "framerate", GST_TYPE_FRACTION, 0, 1, NULL);
    GST_INFO_OBJECT (self, "size %ux%u", self->width, self->height);
    if (!gst_base_src_set_caps (GST_BASE_SRC (self), caps)) {
      gst_caps_unref (caps);
      return GST_FLOW_NOT_NEGOTIATED;
    }
    gst_caps_unref (caps);
  }

  *outbuf = self->pending;
  self->pending = NULL;

  /* Live: stamp frames with the pipeline's running time. */
  clock = gst_element_get_clock (GST_ELEMENT (self));
  if (clock) {
    now = gst_clock_get_time (clock) - gst_element_get_base_time (GST_ELEMENT
        (self));
    gst_object_unref (clock);
    GST_BUFFER_PTS (*outbuf) = now;
    GST_BUFFER_DTS (*outbuf) = GST_CLOCK_TIME_NONE;
  }
  return GST_FLOW_OK;
}

static void
gst_ws_display_src_set_property (GObject * object, guint id,
    const GValue * value, GParamSpec * pspec)
{
  GstWsDisplaySrc *self = GST_WS_DISPLAY_SRC (object);

  switch (id) {
    case PROP_WINDOW:
      self->window = g_value_get_uint (value);
      break;
    case PROP_SHOW_CURSOR:
      self->show_cursor = g_value_get_boolean (value);
      break;
    case PROP_WIDTH:
      self->out_width = g_value_get_uint (value);
      break;
    case PROP_HEIGHT:
      self->out_height = g_value_get_uint (value);
      break;
    case PROP_MAX_FPS:
      self->max_fps = g_value_get_uint (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
  }
}

static void
gst_ws_display_src_get_property (GObject * object, guint id, GValue * value,
    GParamSpec * pspec)
{
  GstWsDisplaySrc *self = GST_WS_DISPLAY_SRC (object);

  switch (id) {
    case PROP_WINDOW:
      g_value_set_uint (value, self->window);
      break;
    case PROP_SHOW_CURSOR:
      g_value_set_boolean (value, self->show_cursor);
      break;
    case PROP_WIDTH:
      g_value_set_uint (value, self->out_width);
      break;
    case PROP_HEIGHT:
      g_value_set_uint (value, self->out_height);
      break;
    case PROP_MAX_FPS:
      g_value_set_uint (value, self->max_fps);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
  }
}

static void
gst_ws_display_src_init (GstWsDisplaySrc * self)
{
  self->show_cursor = TRUE;
  self->max_fps = 30;
  gst_base_src_set_live (GST_BASE_SRC (self), TRUE);
  gst_base_src_set_format (GST_BASE_SRC (self), GST_FORMAT_TIME);
}

static void
gst_ws_display_src_class_init (GstWsDisplaySrcClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
  GstBaseSrcClass *bsrc_class = GST_BASE_SRC_CLASS (klass);
  GstPushSrcClass *psrc_class = GST_PUSH_SRC_CLASS (klass);

  gobject_class->set_property = gst_ws_display_src_set_property;
  gobject_class->get_property = gst_ws_display_src_get_property;

  g_object_class_install_property (gobject_class, PROP_WINDOW,
      g_param_spec_uint ("window", "Window",
          "The window to capture; 0 for the whole screen", 0, G_MAXUINT32, 0,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_SHOW_CURSOR,
      g_param_spec_boolean ("show-cursor", "Show cursor",
          "Draw the pointer in the frames", TRUE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_WIDTH,
      g_param_spec_uint ("width", "Width",
          "Width of the frames; 0 for the source's", 0, 16384, 0,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_HEIGHT,
      g_param_spec_uint ("height", "Height",
          "Height of the frames; 0 for the source's", 0, 16384, 0,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
  g_object_class_install_property (gobject_class, PROP_MAX_FPS,
      g_param_spec_uint ("max-fps", "Maximum frame rate",
          "At most this many frames a second; 0 for no limit", 0, 240, 30,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  gst_element_class_set_static_metadata (element_class,
      "NextBSD screen source", "Source/Video",
      "The screen or a window, from WindowServer's capture streams",
      "The NextBSD Project");
  gst_element_class_add_static_pad_template (element_class, &src_template);

  bsrc_class->start = gst_ws_display_src_start;
  bsrc_class->stop = gst_ws_display_src_stop;
  bsrc_class->unlock = gst_ws_display_src_unlock;
  bsrc_class->unlock_stop = gst_ws_display_src_unlock_stop;
  bsrc_class->get_caps = gst_ws_display_src_get_caps;
  psrc_class->create = gst_ws_display_src_create;

  GST_DEBUG_CATEGORY_INIT (gst_ws_display_src_debug, "wsdisplaysrc", 0,
      "NextBSD screen source");
}

/* ---- wsdisplaydeviceprovider ----------------------------------------
 * One device, the whole screen, whose element is a wsdisplaysrc: what
 * WebKit (and GstDeviceMonitor users) take for display capture on NextBSD.
 * Its device class is Source/Video/Screen, so camera lists leave it out.
 */
#define GST_TYPE_WS_DISPLAY_DEVICE (gst_ws_display_device_get_type ())
G_DECLARE_FINAL_TYPE (GstWsDisplayDevice, gst_ws_display_device, GST,
    WS_DISPLAY_DEVICE, GstDevice)

struct _GstWsDisplayDevice
{
  GstDevice parent;
};

G_DEFINE_TYPE (GstWsDisplayDevice, gst_ws_display_device, GST_TYPE_DEVICE);

static GstElement *
gst_ws_display_device_create_element (GstDevice * device, const gchar * name)
{
  return gst_element_factory_make ("wsdisplaysrc", name);
}

static void
gst_ws_display_device_init (GstWsDisplayDevice * self)
{
}

static void
gst_ws_display_device_class_init (GstWsDisplayDeviceClass * klass)
{
  GST_DEVICE_CLASS (klass)->create_element =
      gst_ws_display_device_create_element;
}

#define GST_TYPE_WS_DISPLAY_DEVICE_PROVIDER (gst_ws_display_device_provider_get_type ())
G_DECLARE_FINAL_TYPE (GstWsDisplayDeviceProvider,
    gst_ws_display_device_provider, GST, WS_DISPLAY_DEVICE_PROVIDER,
    GstDeviceProvider)

struct _GstWsDisplayDeviceProvider
{
  GstDeviceProvider parent;
};

G_DEFINE_TYPE (GstWsDisplayDeviceProvider, gst_ws_display_device_provider,
    GST_TYPE_DEVICE_PROVIDER);

/* The device's caps are the screen's real size in pixels (points times
 * scale): users such as WebKit take the frame size from them, and a range
 * gives them none. */
static GstCaps *
screen_caps (void)
{
  ws_connection_t *conn = ws_connect ("wsdisplaydeviceprovider", 0);
  const ws_screen_info_t *screen = conn ? ws_main_screen (conn) : NULL;
  GstCaps *caps;

  if (screen && screen->width && screen->height) {
    guint scale = screen->scale ? screen->scale : 1;
    caps = gst_caps_new_simple ("video/x-raw",
        "format", G_TYPE_STRING, "BGRx",
        "width", G_TYPE_INT, (gint) (screen->width * scale),
        "height", G_TYPE_INT, (gint) (screen->height * scale),
        "framerate", GST_TYPE_FRACTION_RANGE, 0, 1, 60, 1, NULL);
  } else
    caps = gst_caps_new_simple ("video/x-raw",
        "format", G_TYPE_STRING, "BGRx",
        "width", GST_TYPE_INT_RANGE, 1, 16384,
        "height", GST_TYPE_INT_RANGE, 1, 16384,
        "framerate", GST_TYPE_FRACTION_RANGE, 0, 1, 60, 1, NULL);
  if (conn)
    ws_disconnect (conn);
  return caps;
}

static GList *
gst_ws_display_device_provider_probe (GstDeviceProvider * provider)
{
  GstCaps *caps = screen_caps ();
  GstStructure *props = gst_structure_new ("properties",
      "device.api", G_TYPE_STRING, "windowserver", NULL);
  GstDevice *device = g_object_new (GST_TYPE_WS_DISPLAY_DEVICE,
      "display-name", "Entire Screen",
      "device-class", "Source/Video/Screen",
      "caps", caps, "properties", props, NULL);

  gst_caps_unref (caps);
  gst_structure_free (props);
  return g_list_append (NULL, gst_object_ref_sink (device));
}

static void
gst_ws_display_device_provider_init (GstWsDisplayDeviceProvider * self)
{
}

static void
gst_ws_display_device_provider_class_init (GstWsDisplayDeviceProviderClass *
    klass)
{
  GstDeviceProviderClass *dp_class = GST_DEVICE_PROVIDER_CLASS (klass);

  dp_class->probe = gst_ws_display_device_provider_probe;
  gst_device_provider_class_set_static_metadata (dp_class,
      "NextBSD screen device provider", "Source/Video/Screen",
      "The screen, as a device for screen sharing", "The NextBSD Project");
}

static gboolean
plugin_init (GstPlugin * plugin)
{
  return gst_element_register (plugin, "wsdisplaysrc", GST_RANK_PRIMARY,
      GST_TYPE_WS_DISPLAY_SRC)
      && gst_device_provider_register (plugin, "wsdisplaydeviceprovider",
      GST_RANK_PRIMARY, GST_TYPE_WS_DISPLAY_DEVICE_PROVIDER);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, wsdisplay,
    "NextBSD WindowServer screen capture", plugin_init, "1.0", "BSD",
    "NextBSD", "https://www.nextbsd.org/")
