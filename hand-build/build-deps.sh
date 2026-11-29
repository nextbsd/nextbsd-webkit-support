#!/bin/sh
# WebKit's libraries, by hand on the XPS (nextbsd-webkit-support#3).
# Usage: build-deps.sh name... ; each step logs to /root/wk/build/<name>.log
set -e
J=16; P=/usr/local; S=/root/wk/src; B=/root/wk/build
# This checkout (for its own sources, such as src/gst-wsdisplay).
HERE=$(cd "$(dirname "$0")/.." && pwd)
export PATH=$P/bin:$PATH
# Mesa's GL/EGL headers are in /usr/X11/include, not always passed on by gst-gl.
export CFLAGS="-O2 -I/usr/X11/include" CXXFLAGS="-O2 -I/usr/X11/include"
export PKG_CONFIG_PATH=$P/lib/pkgconfig:$P/libdata/pkgconfig:/usr/libdata/pkgconfig:/usr/X11/lib/pkgconfig
cd $B
src() { rm -rf "$2"; tar xf "$S/$1"; cd "$2"; }
# environ comes from crt1, not libc (as on FreeBSD), so shared libraries link lazily.
mesonb() { meson setup _b --prefix=$P --libdir=lib --buildtype=release -Db_lundef=false "$@"; ninja -C _b -j$J; ninja -C _b install; }
# config.guess doesn't know NextBSD: give autoconf the triple clang uses.
confb() { ./configure --build=x86_64-unknown-freebsd15.1 --prefix=$P "$@"; gmake -j$J; gmake install; }
cmakeb() { cmake -S . -B _b -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_INSTALL_LIBDIR=lib "$@"; ninja -C _b -j$J; ninja -C _b install; }
for n in "$@"; do
  echo "=== $n $(date +%T)"
  (
  case $n in
  pcre2) src pcre2-10.45.tar.bz2 pcre2-10.45; cmakeb -DBUILD_SHARED_LIBS=ON -DPCRE2_SUPPORT_JIT=ON -DPCRE2_BUILD_TESTS=OFF ;;
  glib) src glib-2.84.4.tar.xz glib-2.84.4
     # NextBSD has <mach/mach_time.h> but GLib's Mach clock is for macOS: use clock_gettime as on FreeBSD.
     sed -i '' "/'mach\/mach_time.h',/d" meson.build
     mesonb -Db_lundef=false -Dtests=false -Dintrospection=disabled -Dman-pages=disabled -Ddocumentation=false -Dsysprof=disabled -Dlibmount=disabled -Dselinux=disabled -Dxattr=false -Ddtrace=disabled -Dsystemtap=disabled ;;
  bison) src bison-3.8.2.tar.xz bison-3.8.2; confb M4=/usr/bin/gm4 --disable-nls ;;
  flex) src flex-2.6.4.tar.gz flex-2.6.4; confb M4=/usr/bin/gm4 --disable-nls ac_cv_func_reallocarray=yes ;;
  libyaml) src yaml-0.2.5.tar.gz yaml-0.2.5; confb --disable-static ;;
  libxml2) src libxml2-2.13.8.tar.xz libxml2-2.13.8; cmakeb -DBUILD_SHARED_LIBS=ON -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_TESTS=OFF -DLIBXML2_WITH_PROGRAMS=ON -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ICU=OFF ;;
  libxslt) src libxslt-1.1.43.tar.xz libxslt-1.1.43; cmakeb -DBUILD_SHARED_LIBS=ON -DLIBXSLT_WITH_PYTHON=OFF -DLIBXSLT_WITH_TESTS=OFF -DLIBXSLT_WITH_PROGRAMS=ON -DLibXml2_DIR=/usr/local/lib/cmake/libxml2-2.13.8 ;;
  libogg) src libogg-1.3.5.tar.xz libogg-1.3.5; confb --disable-static ;;
  libvorbis) src libvorbis-1.3.7.tar.xz libvorbis-1.3.7; confb --disable-static --disable-docs ;;
  libpsl) src libpsl-0.21.5.tar.gz libpsl-0.21.5; mesonb -Druntime=no -Dtests=false -Ddocs=false ;;
  nghttp2) src nghttp2-1.64.0.tar.xz nghttp2-1.64.0; cmakeb -DENABLE_LIB_ONLY=ON -DBUILD_TESTING=OFF -DENABLE_DOC=OFF ;;
  libsoup) src libsoup-3.6.5.tar.xz libsoup-3.6.5; mesonb -Dtests=false -Dvapi=disabled -Dintrospection=disabled -Dgssapi=disabled -Dntlm=disabled -Dbrotli=disabled -Dtls_check=false -Dsysprof=disabled -Ddocs=disabled -Dpkcs11_tests=disabled -Dautobahn=disabled ;;
  glib-networking) src glib-networking-2.80.1.tar.xz glib-networking-2.80.1; mesonb -Dgnutls=enabled -Dopenssl=disabled -Dlibproxy=disabled -Dgnome_proxy=disabled -Dinstalled_tests=false ;;
  harfbuzz) src harfbuzz-11.2.1.tar.xz harfbuzz-11.2.1; mesonb -Dicu=enabled -Dfreetype=enabled -Dglib=enabled -Dgobject=disabled -Dcairo=disabled -Dtests=disabled -Ddocs=disabled -Dintrospection=disabled -Dutilities=disabled ;;
  libwebp) src libwebp-1.5.0.tar.gz libwebp-1.5.0; cmakeb -DBUILD_SHARED_LIBS=ON -DWEBP_BUILD_ANIM_UTILS=OFF -DWEBP_BUILD_CWEBP=OFF -DWEBP_BUILD_DWEBP=OFF -DWEBP_BUILD_GIF2WEBP=OFF -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_VWEBP=OFF -DWEBP_BUILD_WEBPINFO=OFF -DWEBP_BUILD_WEBPMUX=OFF -DWEBP_BUILD_EXTRAS=OFF ;;
  libgpg-error) src libgpg-error-1.55.tar.bz2 libgpg-error-1.55; confb --disable-doc --disable-tests --disable-nls ;;
  libgcrypt) src libgcrypt-1.11.1.tar.bz2 libgcrypt-1.11.1; confb --disable-doc --with-libgpg-error-prefix=$P LIBS=-lpthread ;;
  libtasn1) src libtasn1-4.20.0.tar.gz libtasn1-4.20.0; confb --disable-doc --disable-valgrind-tests ;;
  # ---- WebRTC (nextbsd/nextbsd#740): libwebrtc wants these from the system ----
  libevent) src libevent-2.1.12-stable.tar.gz libevent-2.1.12-stable; cmakeb -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DEVENT__DISABLE_TESTS=ON -DEVENT__DISABLE_OPENSSL=ON -DEVENT__DISABLE_MBEDTLS=ON -DEVENT__DISABLE_SAMPLES=ON -DEVENT__DISABLE_BENCHMARK=ON -DEVENT__DISABLE_REGRESS=ON -DEVENT__LIBRARY_TYPE=SHARED ;;
  # NextBSD's screen for screen sharing: this repository's src/gst-wsdisplay.
  gst-wsdisplay) rm -rf gst-wsdisplay; cp -R "${WEBKIT_SUPPORT:-$HERE}/src/gst-wsdisplay" gst-wsdisplay; cd gst-wsdisplay; mesonb ;;
  opus) src opus-1.5.2.tar.gz opus-1.5.2; mesonb -Dtests=disabled -Ddocs=disabled -Dextra-programs=disabled ;;
  gstreamer) src gstreamer-1.28.9.tar.xz gstreamer-1.28.9; mesonb -Dtests=disabled -Dexamples=disabled -Ddoc=disabled -Dnls=disabled -Dintrospection=disabled -Dlibunwind=disabled -Dlibdw=disabled -Dbenchmarks=disabled -Dptp-helper=disabled ;;
  gst-base) src gst-plugins-base-1.28.9.tar.xz gst-plugins-base-1.28.9; mesonb -Dtests=disabled -Dexamples=disabled -Ddoc=disabled -Dnls=disabled -Dintrospection=disabled -Dx11=disabled -Dxvideo=disabled -Dxshm=disabled -Dalsa=disabled -Dcdparanoia=disabled -Dlibvisual=disabled ;;
  gst-good) src gst-plugins-good-1.28.9.tar.xz gst-plugins-good-1.28.9; mesonb -Dtests=disabled -Dexamples=disabled -Ddoc=disabled -Dnls=disabled -Dv4l2=disabled -Dximagesrc=disabled -Dpulse=disabled -Dqt5=disabled -Dqt6=disabled ;;
  gst-bad) src gst-plugins-bad-1.28.9.tar.xz gst-plugins-bad-1.28.9; mesonb -Dtests=disabled -Dexamples=disabled -Ddoc=disabled -Dnls=disabled -Dintrospection=disabled -Dx11=disabled -Dwayland=disabled -Dvulkan=disabled -Dva=disabled -Dmsdk=disabled -Dqsv=disabled ;;
  gst-libav) src gst-libav-1.28.9.tar.xz gst-libav-1.28.9; mesonb -Dtests=disabled -Ddoc=disabled ;;
  *) echo "unknown $n"; exit 1 ;;
  esac
  ) > $B/$n.log 2>&1 || { echo "FAILED $n (see $B/$n.log)"; tail -25 $B/$n.log; exit 1; }
done
echo "=== done $(date +%T)"
