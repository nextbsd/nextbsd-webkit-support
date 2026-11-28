#!/bin/sh
# Configure WebKit (WPE + GNUstep) on the XPS: gnustep-browser README §1.10,
# with WebRTC/media stream off (their audio is ALSA) and the options upstream
# no longer has dropped. libxml2/libxslt are /usr/local's (base has 2.9.13). NextBSD's ICU is one library, libicucore
# (nextbsd-userland#441), with unversioned symbols.
set -e
export PATH=/usr/local/bin:/System/Library/Tools:$PATH
export PKG_CONFIG_PATH=/usr/local/lib/pkgconfig:/usr/local/libdata/pkgconfig:/usr/libdata/pkgconfig:/usr/X11/lib/pkgconfig:/System/Library/Libraries/pkgconfig
export LANG=C.UTF-8 LC_ALL=C.UTF-8
cd /root/wk/WebKit
cmake -S . -B ../webkit-build -GNinja \
  -DPORT=WPE -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_C_FLAGS="-I/usr/X11/include -DU_DISABLE_RENAMING=1" -DCMAKE_CXX_FLAGS="-I/usr/X11/include -DU_DISABLE_RENAMING=1" \
  -DICU_INCLUDE_DIR=/usr/include/icucore \
  -DCMAKE_PREFIX_PATH=/usr/local \
  -DLIBXML2_INCLUDE_DIR=/usr/local/include/libxml2 -DLIBXML2_LIBRARY=/usr/local/lib/libxml2.so \
  -DLIBXSLT_INCLUDE_DIR=/usr/local/include -DLIBXSLT_LIBRARY=/usr/local/lib/libxslt.so \
  -DLIBXSLT_EXSLT_LIBRARY=/usr/local/lib/libexslt.so \
  -DICU_UC_LIBRARY_RELEASE=/usr/lib/system/libicucore.so \
  -DICU_I18N_LIBRARY_RELEASE=/usr/lib/system/libicucore.so \
  -DICU_DATA_LIBRARY_RELEASE=/usr/lib/system/libicucore.so \
  -DENABLE_WPE_PLATFORM_HEADLESS=ON -DENABLE_WPE_GNUSTEP_API=ON \
  -DENABLE_WPE_LEGACY_API=OFF -DENABLE_WPE_QT_API=OFF \
  -DENABLE_WPE_PLATFORM_WAYLAND=OFF -DENABLE_WPE_PLATFORM_DRM=OFF \
  -DUSE_GBM=OFF -DUSE_LIBDRM=ON \
  -DENABLE_WEBDRIVER=OFF \
  -DUSE_GSTREAMER=ON -DENABLE_VIDEO=ON -DENABLE_WEB_AUDIO=ON \
  -DENABLE_MEDIA_SOURCE=ON -DENABLE_MEDIA_STREAM=OFF -DENABLE_WEB_RTC=OFF \
  -DENABLE_MEDIA_RECORDER=OFF -DENABLE_WEB_CODECS=OFF \
  -DENABLE_SPEECH_SYNTHESIS=OFF \
  -DUSE_AVIF=OFF -DUSE_JPEGXL=OFF -DUSE_WOFF2=OFF -DUSE_LCMS=OFF \
  -DENABLE_SPELLCHECK=OFF -DUSE_LIBHYPHEN=OFF \
  -DENABLE_INTROSPECTION=OFF -DENABLE_DOCUMENTATION=OFF \
  -DENABLE_JOURNALD_LOG=OFF -DUSE_LIBBACKTRACE=OFF \
  -DENABLE_BUBBLEWRAP_SANDBOX=OFF -DUSE_ATK=OFF -DUSE_FLITE=OFF \
  -DENABLE_GAMEPAD=OFF -DENABLE_WEBXR=OFF -DENABLE_MINIBROWSER=OFF \
  -DUSE_SYSPROF_CAPTURE=OFF \
  -DUSE_SYSTEM_MALLOC=ON \
  -DCMAKE_INSTALL_PREFIX=/System \
  -DCMAKE_INSTALL_LIBDIR=Library/Libraries \
  -DCMAKE_INSTALL_INCLUDEDIR=Library/Headers \
  "-DCMAKE_INSTALL_DATADIR=Library/Application Support" \
  -DLIB_INSTALL_DIR=/System/Library/Libraries \
  -DEXEC_INSTALL_DIR=/System/Library/Tools \
  -DLIBEXEC_INSTALL_DIR=/System/Library/Libraries/wpe-webkit-2.0
