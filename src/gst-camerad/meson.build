# gst-camerad: NextBSD's cameras as a GStreamer source (camerasrc) and
# devices (cameradeviceprovider), from camerad (nextbsd/nextbsd#657). WebKit
# finds cameras through it for getUserMedia; see gstcamerasrc.c.
project('gst-camerad', 'c', version : '1.0', license : 'BSD-2-Clause')

gst = dependency('gstreamer-1.0', version : '>= 1.20')
gstbase = dependency('gstreamer-base-1.0')
gstvideo = dependency('gstreamer-video-1.0')

# libCameraClient, from nextbsd-userland, is in /usr/lib/system. Its .pc
# file adds an rpath for programs; rtld searches /usr/lib/system anyway and
# a plugin carries none, so the library is found here directly.
cc = meson.get_compiler('c')
sysroot = meson.get_external_property('sys_root', '')
cameraclient = cc.find_library('CameraClient',
  dirs : [sysroot + '/usr/lib/system'],
  has_headers : ['CameraClient/CameraClient.h'])

c_args = ['-DPACKAGE="gst-camerad"']
# camera_running_mode() came after the first libCameraClient: without it a
# camera another program runs in some other mode only shows up as "busy".
if cc.has_function('camera_running_mode', dependencies : cameraclient,
    prefix : '#include <CameraClient/CameraClient.h>')
  c_args += '-DHAVE_CAMERA_RUNNING_MODE'
endif

shared_module('gstcamerad', 'gstcamerasrc.c',
  dependencies : [gst, gstbase, gstvideo, cameraclient],
  c_args : c_args,
  install : true,
  install_dir : get_option('libdir') / 'gstreamer-1.0')
