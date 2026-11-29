# gst-wsdisplay: NextBSD's screen as a GStreamer source (wsdisplaysrc) and a
# device (wsdisplaydeviceprovider), from WindowServer's capture streams. WebKit
# uses it for screen sharing (getDisplayMedia); see gstwsdisplaysrc.c.
project('gst-wsdisplay', 'c', version : '1.0', license : 'BSD-2-Clause')

gst = dependency('gstreamer-1.0', version : '>= 1.20')
gstbase = dependency('gstreamer-base-1.0')
gstvideo = dependency('gstreamer-video-1.0')
wsclient = meson.get_compiler('c').find_library('WindowServerClient')

shared_module('gstwsdisplay', 'gstwsdisplaysrc.c',
  dependencies : [gst, gstbase, gstvideo, wsclient],
  c_args : ['-DPACKAGE="gst-wsdisplay"'],
  install : true,
  install_dir : get_option('libdir') / 'gstreamer-1.0')
