#!/usr/bin/env bash
# =============================================================================
# build-webkit-support.sh — cross-build driver for nextbsd-webkit-support
# =============================================================================
#
# Builds the libraries WebKit needs on NextBSD (E52, nextbsd/nextbsd#740;
# nextbsd-webkit-support#3) for ONE architecture, from pinned upstream release
# tarballs, into the /usr prefix with upstream sonames: GLib, libsoup and its
# networking, HarfBuzz, libwebp, libgcrypt and libtasn1, and GStreamer 1.28
# with the base, good, bad and libav plugins. These are the libraries and
# versions of the XPS hand build (hand-build/build-deps.sh), which ran WebKit
# and the browser, plus NextBSD's own GStreamer plugins for the screen
# (gst-wsdisplay) and cameras (gst-camerad). Same shape as
# nextbsd-gnustep-support (wiki: Source-Repo-Conventions).
#
# For each component, in COMPONENTS order:
#   1. fetch:   download the tarball named in sources.lock, refuse it unless
#               its SHA-256 matches, unpack it under .build/src/;
#   2. patch:   apply patches/<name>/series in order (each patch must state
#               its Origin:);
#   3. build:   the upstream build system as it is, out of tree: autotools
#               (cross/autotools/<arch>.site, --host=<triple>), CMake
#               (cross/cmake/<arch>.cmake) or meson (cross/meson/<arch>.ini),
#               installed with DESTDIR into .build/<name>-root-<arch>/;
#   4. stage:   check and tidy that install, then copy it into $SYSROOT (so
#               later components find its headers, .pc files and libraries)
#               and into $DESTDIR (the published artifact).
#
# Nothing here uses FreeBSD packages, the ports tree or ports tools. What
# these libraries need from the system comes from the sysroot CI stages:
#   - compat's base: libc, libm, libthr, zlib, iconv, libelf;
#   - nextbsd-userland: libffi (GLib), ICU as libicucore (HarfBuzz) and
#     libCameraClient (gst-camerad);
#   - nextbsd-displayserver-support: freetype and fontconfig (HarfBuzz);
#   - nextbsd-xlibs and nextbsd-mesa, in /usr/X11: EGL and GLES (GStreamer GL);
#   - nextbsd-gnustep-support: GnuTLS (glib-networking), SQLite (libsoup),
#     FFmpeg (gst-libav), libpng and libjpeg (GStreamer's image plugins).
# Those files are build input only and never reach $DESTDIR.
#
# EXECUTION CONTEXT (set up by CI before this runs)
#   Inside the nextbsd-toolchain container (pinned clang/lld 19.1.7 in
#   $CROSS_BINDIR, meson, ninja, cmake, pkgconf, autotools, python3, flex,
#   bison), with the artifacts above extracted into $SYSROOT, plus the build
#   host's GLib code generators (glib-mkenums, glib-genmarshal,
#   glib-compile-resources), which GStreamer's and libsoup's builds run.
#
# USAGE
#   ./build-webkit-support.sh             every component, in COMPONENTS order
#   ./build-webkit-support.sh libsoup     named components only (their
#                                         dependencies must already be in
#                                         $SYSROOT/usr)
# =============================================================================

set -euo pipefail

# ---- required environment ----------------------------------------------------
: "${T:?set T to the target (amd64 / arm64)}"
: "${TA:?set TA to the target_arch (amd64 / aarch64)}"
: "${SYSROOT:?set SYSROOT to the staged NextBSD base}"
: "${CROSS_BINDIR:?set CROSS_BINDIR to the dir holding the cross clang/lld}"
: "${DESTDIR:=/stage}"

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="$ROOT/.build"
DL="$BUILD/dl"
LOCK="$ROOT/sources.lock"
PATCHES="$ROOT/patches"
GS_CROSS="$ROOT/cross"

# Install prefix: /usr, as nextbsd-gnustep-support. .pc files go in FreeBSD
# base's /usr/libdata/pkgconfig whatever the upstream default, so one
# directory goes on pkgconf's path. NextBSD X and Mesa (/usr/X11) are only
# read, for GStreamer's GL library.
PREFIX=/usr
PCDIR=$PREFIX/libdata/pkgconfig
X_PREFIX=/usr/X11
X_PCDIR=$X_PREFIX/lib/pkgconfig

case "$T" in
    amd64) CROSS_TRIPLE=x86_64-unknown-freebsd ;;
    arm64) CROSS_TRIPLE=aarch64-unknown-freebsd ;;
    *)     echo "FAIL: unsupported T=$T (amd64 / arm64)" >&2; exit 1 ;;
esac
BUILD_TRIPLE="$(uname -m)-pc-linux-gnu"
JOBS=-j"$(nproc 2>/dev/null || echo 2)"

SYSROOT="$(cd "$SYSROOT" && pwd)"
export SYSROOT DESTDIR CROSS_BINDIR GS_CROSS

# pkgconf only, and only the sysroot's .pc directories: never the build
# host's. (meson builds get the same pair from the cross file instead; see
# meson_build.)
export PKG_CONFIG=pkgconf
export PKG_CONFIG_LIBDIR="$SYSROOT$PCDIR:$SYSROOT$X_PCDIR"
export PKG_CONFIG_SYSROOT_DIR="$SYSROOT"
unset PKG_CONFIG_PATH

READELF="$CROSS_BINDIR/llvm-readelf"

# Where the target's run-time linker finds libraries: base and this repo in
# /lib and /usr/lib, userland's libicucore in /usr/lib/system, X and Mesa in
# /usr/X11/lib.
LIBDIRS="/lib /usr/lib /usr/lib/system $X_PREFIX/lib"

# ---- helpers -----------------------------------------------------------------
comp() { echo; echo "==> [$T/$TA] $*"; }
note() { echo "    - $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

# lock_field <name> <version|sha256|url>: a component's pin from sources.lock.
lock_field() {
    local name="$1" field="$2" col
    case "$field" in
        version) col=2 ;;
        sha256)  col=3 ;;
        url)     col=4 ;;
        *)       fail "lock_field: unknown field $field" ;;
    esac
    awk -v n="$name" -v c="$col" '$1 == n && $1 !~ /^#/ { print $c; found=1 } END { exit !found }' "$LOCK" \
        || fail "$name is not pinned in sources.lock"
}

# needed_check <obj> <lib>: a staged object links a given library (a cross
# `readelf -d` check; we cannot exec target binaries on the runner).
needed_check() {
    local obj="$1" want="$2"
    "$READELF" -d "$obj" 2>/dev/null | grep -q "NEEDED.*\[$want" \
        || fail "$obj missing DT_NEEDED $want"
    note "DT_NEEDED ok: $(basename "$obj") -> $want"
}

# needed_resolve_check <obj>: every DT_NEEDED of a staged object is a library
# the target has in one of $LIBDIRS (all in $SYSROOT by now), and the object
# carries no DT_RPATH/DT_RUNPATH, so nothing records a build path or a
# private search path.
needed_resolve_check() {
    local obj="$1" dyn n d found
    dyn=$("$READELF" -d "$obj") || fail "$obj: cannot read its dynamic section"
    if printf '%s\n' "$dyn" | grep -E '\((RPATH|RUNPATH)\)'; then
        fail "${obj#"$DESTDIR"} carries an RPATH/RUNPATH"
    fi
    for n in $(printf '%s\n' "$dyn" | sed -n 's/.*(NEEDED).*\[\(.*\)\]$/\1/p'); do
        found=
        for d in $LIBDIRS; do
            if [ -e "$SYSROOT$d/$n" ]; then found=$d; break; fi
        done
        [ -n "$found" ] || fail "${obj#"$DESTDIR"}: DT_NEEDED $n is in none of $LIBDIRS"
    done
}

# resolve_all: needed_resolve_check on every shared object and program the
# current component staged.
resolve_all() {
    local f n=0
    while IFS= read -r f; do
        needed_resolve_check "$DESTDIR/${f#./}"
        n=$((n + 1))
    done < <(cd "$COMP_ROOT" && find . -type f \( -name '*.so' -o -name '*.so.*' -o -perm -u+x \) \
                 ! -name '*.py' ! -name '*-config' ! -name 'gpgrt-config' \
                 -exec sh -c 'head -c4 "$1" | grep -q ELF' _ {} \; -print)
    note "DT_NEEDED resolve, no RPATH/RUNPATH: $n ELF files"
}

# soname_check <lib> <soname>: the staged library (by its development link in
# $DESTDIR/usr/lib) carries the upstream soname, and the soname link exists.
soname_check() {
    local lib="$DESTDIR$PREFIX/lib/$1" want="$2"
    [ -e "$lib" ] || fail "$1 was not staged"
    "$READELF" -d "$lib" 2>/dev/null | grep -q "SONAME.*\[$want\]" \
        || fail "$1 does not have SONAME $want"
    [ -e "$DESTDIR$PREFIX/lib/$want" ] || fail "$want was not staged"
    note "SONAME ok: $want"
}

# pc_check <module> [version]: the staged .pc resolves through pkgconf the way
# later components (and builds on the machine) see it, and, if given, at that
# version.
pc_check() {
    local mod="$1" want="${2:-}" got
    got=$(pkgconf --modversion "$mod") || fail "pkgconf cannot resolve $mod"
    pkgconf --cflags --libs "$mod" >/dev/null || fail "pkgconf cannot resolve $mod's dependencies"
    [ -z "$want" ] || [ "$got" = "$want" ] || fail "$mod.pc is version $got, expected $want"
    note "pkgconf ok: $mod $got"
}

# fetch <name>: download (cached in .build/dl), verify and unpack the pinned
# tarball, apply the patch series. Sets SRC_DIR and VERSION.
fetch() {
    local name="$1" url sha file got
    VERSION=$(lock_field "$name" version)
    url=$(lock_field "$name" url)
    sha=$(lock_field "$name" sha256)
    file="$DL/$name-$(basename "$url")"
    mkdir -p "$DL"
    if [ ! -f "$file" ]; then
        note "fetch $url"
        curl -fsSL --retry 3 -o "$file.part" "$url"
        mv "$file.part" "$file"
    fi
    got=$(sha256sum "$file" | cut -d' ' -f1)
    [ "$got" = "$sha" ] || { rm -f "$file"; fail "$name: SHA-256 mismatch for $(basename "$url") (got $got, sources.lock has $sha)"; }
    note "$name $VERSION, sha256 ok"
    SRC_DIR="$BUILD/src/$name-$VERSION"
    rm -rf "$SRC_DIR"
    mkdir -p "$SRC_DIR"
    tar -xf "$file" -C "$SRC_DIR" --strip-components=1
    apply_patches "$name"
}

# apply_patches <name>: patches/<name>/series lists the patches in order, one
# per line (# comments allowed). Every *.patch in the directory must be listed,
# and every patch must say where it came from in an `Origin:` header line
# (DEP-3 style: upstream commit or MR, or "NextBSD" for our own).
apply_patches() {
    local name="$1" dir="$PATCHES/$1" p n=0
    [ -d "$dir" ] || return 0
    [ -f "$dir/series" ] || fail "patches/$name has no series file"
    for p in "$dir"/*.patch; do
        [ -e "$p" ] || continue
        grep -qx "$(basename "$p")" "$dir/series" || fail "patches/$name/$(basename "$p") is not listed in series"
    done
    while read -r p; do
        case "$p" in ''|'#'*) continue ;; esac
        [ -f "$dir/$p" ] || fail "patches/$name/series lists missing $p"
        grep -q '^Origin:' "$dir/$p" || fail "patches/$name/$p has no Origin: line"
        patch -d "$SRC_DIR" -p1 --forward --batch --quiet < "$dir/$p" || fail "patches/$name/$p does not apply"
        note "patch $p"
        n=$((n + 1))
    done < "$dir/series"
    note "$n patch(es) applied"
}

# fresh_dirs <name>: fresh out-of-tree build and install-root directories.
fresh_dirs() {
    local name="$1"
    COMP_BUILD="$BUILD/$name-$T"
    COMP_ROOT="$BUILD/$name-root-$T"
    rm -rf "$COMP_BUILD" "$COMP_ROOT"
    mkdir -p "$COMP_BUILD" "$COMP_ROOT"
}

# autotools_build [configure options...]: upstream configure in --host mode with
# the arch's CONFIG_SITE, out of tree; make; make install into $COMP_ROOT.
autotools_build() {
    (
        cd "$COMP_BUILD"
        CONFIG_SITE="$GS_CROSS/autotools/$T.site" \
        "$SRC_DIR/configure" \
            --build="$BUILD_TRIPLE" --host="$CROSS_TRIPLE" \
            --with-sysroot="$SYSROOT" \
            --prefix="$PREFIX" --libdir="$PREFIX/lib" \
            --mandir="$PREFIX/share/man" \
            --enable-shared --disable-static \
            --disable-dependency-tracking --disable-silent-rules \
            "$@"
        make $JOBS
        make install DESTDIR="$COMP_ROOT"
    )
}

# cmake_build [cmake -D options...]: configure, build and install $SRC_DIR into
# $COMP_ROOT with the arch's CMake toolchain file (it reads $SYSROOT and
# $CROSS_BINDIR from the environment). No install RPATH: libwebp's CMake
# otherwise records $ORIGIN, and rtld finds /usr/lib without one.
cmake_build() {
    cmake -S "$SRC_DIR" -B "$COMP_BUILD" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$GS_CROSS/cmake/$T.cmake" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_INSTALL_MANDIR=share/man \
        -DBUILD_SHARED_LIBS=ON \
        -DCMAKE_SKIP_INSTALL_RPATH=ON \
        "$@"
    cmake --build "$COMP_BUILD" $JOBS
    DESTDIR="$COMP_ROOT" cmake --install "$COMP_BUILD"
}

# meson_build [meson -D options...]: configure, build and install $SRC_DIR into
# $COMP_ROOT with the arch's cross files. The first is generated here and
# carries this run's paths (sysroot, LLVM binaries); the second is the
# checked-in cross/meson/<arch>.ini, which uses them.
#
# The cross file alone says where the target's .pc files are, so the
# PKG_CONFIG_* variables are taken out of meson's environment: otherwise its
# lookups for the build machine (the GLib code generators GStreamer and
# libsoup run) would read the target's glib-2.0.pc and name /usr/bin tools for
# NextBSD. The build machine's tools are then found on $PATH.
#
# -Db_lundef=false: on FreeBSD `environ` is defined by crt1.o, not libc, so a
# shared library that uses it (GLib, and GStreamer through it) cannot be
# linked with -z defs. FreeBSD's ports build the same way.
meson_build() {
    local paths="$BUILD/cross/paths-$T.ini"
    mkdir -p "$BUILD/cross"
    cat > "$paths" <<EOF
[constants]
sysroot = '$SYSROOT'
llvm_bindir = '$CROSS_BINDIR'
EOF
    env -u PKG_CONFIG_LIBDIR -u PKG_CONFIG_SYSROOT_DIR \
    meson setup "$COMP_BUILD" "$SRC_DIR" \
        --cross-file "$paths" --cross-file "$GS_CROSS/meson/$T.ini" \
        --prefix="$PREFIX" --libdir=lib --mandir=share/man \
        --buildtype=release -Ddefault_library=shared --wrap-mode=nodownload \
        -Db_lundef=false \
        "$@"
    meson compile -C "$COMP_BUILD"
    DESTDIR="$COMP_ROOT" meson install -C "$COMP_BUILD" --no-rebuild
}

# The files CI staged (base, userland and the other repos' artifacts), listed
# while the sysroot doesn't yet hold anything this script installs, so stage
# can refuse a component that would overwrite one. A later partial run reuses
# the list.
base_list() {
    BASE_LIST="$BUILD/base-files-$T.list"
    if [ ! -e "$SYSROOT$PREFIX/include/pcre2.h" ]; then
        (cd "$SYSROOT" && find . ! -type d | sed 's#^\./##' | LC_ALL=C sort) > "$BASE_LIST"
    elif [ ! -f "$BASE_LIST" ]; then
        fail "$SYSROOT already holds this repo's files but $BASE_LIST is missing; start from a fresh sysroot"
    fi
}

# stage <name>: tidy and check $COMP_ROOT, then copy it into $SYSROOT (for the
# components after this one) and $DESTDIR (the artifact).
#   - everything must be under /usr, and nothing may replace a file CI staged;
#   - libtool .la files, docs, info manuals and gettext catalogues (NLS is off:
#     libintl is GLib's stub) are dropped; man pages are kept;
#   - .pc files move to /usr/libdata/pkgconfig and must say prefix=/usr;
#   - no .pc file may name /usr/local or a build-host path.
stage() {
    local name="$1" p="$PREFIX" x="$COMP_ROOT$PREFIX" stray f clash
    [ -d "$x" ] || fail "$name installed nothing under $p"
    stray=$(cd "$COMP_ROOT" && find . -mindepth 1 ! -path ".$p" ! -path ".$p/*")
    [ -z "$stray" ] || fail "$name installed outside $p: $stray"
    find "$x" -name '*.la' -delete
    rm -rf "$x/share/doc" "$x/share/info" "$x/share/gtk-doc" "$x/share/locale"
    for f in lib/pkgconfig share/pkgconfig; do
        if [ -d "$x/$f" ]; then
            mkdir -p "$COMP_ROOT$PCDIR"
            mv "$x/$f"/*.pc "$COMP_ROOT$PCDIR/"
            rmdir "$x/$f"
        fi
    done
    for f in "$COMP_ROOT$PCDIR"/*.pc; do
        [ -e "$f" ] || continue
        [ -L "$f" ] && continue
        grep -q "^prefix=$p\$" "$f" || fail "$(basename "$f"): prefix is not $p"
        if grep -n -F -e /usr/local -e "$ROOT" -e "$SYSROOT" "$f"; then
            fail "$(basename "$f") names /usr/local or a build-host path"
        fi
    done
    find "$x" -type d -empty -delete
    clash=$(cd "$COMP_ROOT" && find . ! -type d | sed 's#^\./##' | LC_ALL=C sort | LC_ALL=C comm -12 - "$BASE_LIST")
    [ -z "$clash" ] || fail "$name would replace files CI staged from the base or another repo: $clash"
    (cd "$COMP_ROOT" && tar -cf - .) | (cd "$SYSROOT" && tar -xf -)
    (cd "$COMP_ROOT" && tar -cf - .) | (cd "$DESTDIR" && tar -xf -)
    note "staged $(cd "$COMP_ROOT" && find . ! -type d | wc -l) files, $(du -sk --apparent-size "$COMP_ROOT" | cut -f1) KiB"
}

# =============================================================================
# Host build tools (from the build machine, never shipped)
# =============================================================================
# GLib's code generators, run during GStreamer's, libsoup's and
# glib-networking's builds. CI installs the build machine's (Ubuntu's
# libglib2.0-dev-bin); they write C source, so their version only has to be
# new enough for the generated code to build against GLib 2.84.
host_glib_tools() {
    local t
    for t in glib-mkenums glib-genmarshal glib-compile-resources; do
        command -v "$t" >/dev/null || fail "$t not found on the build machine (CI installs libglib2.0-dev-bin)"
    done
    note "host tool: $(glib-compile-resources --version 2>/dev/null || echo glib-compile-resources) ($(command -v glib-compile-resources))"
}

# =============================================================================
# Components, in build order
# =============================================================================

# PCRE2 — GLib's regular expressions. 8-bit library only, with the JIT.
build_pcre2() {
    comp "pcre2 [cmake cross]"
    fresh_dirs pcre2
    fetch pcre2
    cmake_build \
        -DBUILD_STATIC_LIBS=OFF -DPCRE2_SUPPORT_JIT=ON \
        -DPCRE2_BUILD_PCRE2_8=ON -DPCRE2_BUILD_PCRE2_16=OFF -DPCRE2_BUILD_PCRE2_32=OFF \
        -DPCRE2_BUILD_PCRE2GREP=OFF -DPCRE2_BUILD_TESTS=OFF \
        -DPCRE2_SUPPORT_LIBBZ2=OFF -DPCRE2_SUPPORT_LIBZ=OFF \
        -DPCRE2_SUPPORT_LIBEDIT=OFF -DPCRE2_SUPPORT_LIBREADLINE=OFF
    # pcre2-config and the CMake package files would name the build paths.
    rm -rf "$COMP_ROOT$PREFIX/bin" "$COMP_ROOT$PREFIX/lib/cmake" "$COMP_ROOT$PREFIX/share/man/man1"
    stage pcre2
    soname_check libpcre2-8.so libpcre2-8.so.0
    soname_check libpcre2-posix.so libpcre2-posix.so.3
    resolve_all
    pc_check libpcre2-8 "$VERSION"
}

# GLib — with GLib's stub libintl (proxy-libintl, libintl.so.8) as its
# subproject: NextBSD's libc has no gettext, and NLS is off. The stub also
# exports GNU gettext's libintl_* names (patches/proxy-libintl). The patch keeps
# GLib off the Mach clock that NextBSD's userland headers would otherwise
# select (it is FreeBSD's clock_gettime underneath).
build_glib() {
    comp "glib [meson cross]"
    local intl lib
    fresh_dirs glib
    fetch proxy-libintl
    intl="$SRC_DIR"
    fetch glib
    rm -rf "$SRC_DIR/subprojects/proxy-libintl"
    cp -R "$intl" "$SRC_DIR/subprojects/proxy-libintl"
    meson_build \
        -Dtests=false -Dinstalled_tests=false -Dintrospection=disabled \
        -Dman-pages=disabled -Ddocumentation=false -Dsysprof=disabled \
        -Dlibmount=disabled -Dselinux=disabled -Dxattr=false -Dlibelf=disabled \
        -Ddtrace=disabled -Dsystemtap=disabled -Dnls=disabled \
        -Dbsymbolic_functions=true
    stage glib
    soname_check libglib-2.0.so libglib-2.0.so.0
    soname_check libgobject-2.0.so libgobject-2.0.so.0
    soname_check libgio-2.0.so libgio-2.0.so.0
    soname_check libgmodule-2.0.so libgmodule-2.0.so.0
    soname_check libgthread-2.0.so libgthread-2.0.so.0
    soname_check libintl.so libintl.so.8
    test -f "$DESTDIR$PREFIX/include/libintl.h" || fail "libintl.h not staged"
    lib="$DESTDIR$PREFIX/lib/libglib-2.0.so.0"
    needed_check "$lib" libpcre2-8.so.0
    needed_check "$lib" libintl.so.8
    needed_check "$DESTDIR$PREFIX/lib/libgobject-2.0.so.0" libffi.so
    if "$CROSS_BINDIR/llvm-nm" -D "$lib" | grep -q mach_absolute_time; then
        fail "libglib uses the Mach clock (patches/glib did not take)"
    fi
    # GNU gettext's names too, for programs built against its libintl.h
    # (FreeBSD's gettext-runtime): patches/proxy-libintl.
    "$CROSS_BINDIR/llvm-nm" -D "$DESTDIR$PREFIX/lib/libintl.so.8" |
        grep -q ' T libintl_bindtextdomain$' ||
        fail "libintl.so.8 lacks GNU gettext's names (patches/proxy-libintl did not take)"
    resolve_all
    for lib in glib-2.0 gobject-2.0 gio-2.0 gmodule-2.0 gthread-2.0; do
        pc_check "$lib" "$VERSION"
    done
}

# libpsl — the public suffix list (libsoup's cookie and HSTS checks), with
# the list built in and no IDNA library at run time.
build_libpsl() {
    comp "libpsl [meson cross]"
    fresh_dirs libpsl
    fetch libpsl
    meson_build -Druntime=no -Dbuiltin=true -Dtests=false -Ddocs=false
    rm -rf "$COMP_ROOT$PREFIX/bin"
    stage libpsl
    soname_check libpsl.so libpsl.so.5
    resolve_all
    pc_check libpsl "$VERSION"
}

# nghttp2 — HTTP/2 for libsoup. The library only.
build_nghttp2() {
    comp "nghttp2 [cmake cross]"
    fresh_dirs nghttp2
    fetch nghttp2
    cmake_build -DENABLE_LIB_ONLY=ON -DBUILD_STATIC_LIBS=OFF -DBUILD_TESTING=OFF -DENABLE_DOC=OFF
    rm -rf "$COMP_ROOT$PREFIX/lib/cmake" "$COMP_ROOT$PREFIX/share/nghttp2"
    stage nghttp2
    soname_check libnghttp2.so libnghttp2.so.14
    resolve_all
    pc_check libnghttp2 "$VERSION"
}

# libsoup 3 — WebKit's HTTP stack. No GSSAPI, NTLM or Brotli; TLS comes from
# glib-networking at run time.
build_libsoup() {
    comp "libsoup [meson cross]"
    host_glib_tools
    fresh_dirs libsoup
    fetch libsoup
    meson_build \
        -Dtests=false -Dvapi=disabled -Dintrospection=disabled -Ddocs=disabled \
        -Dgssapi=disabled -Dntlm=disabled -Dbrotli=disabled -Dtls_check=false \
        -Dsysprof=disabled -Dpkcs11_tests=disabled -Dautobahn=disabled
    stage libsoup
    soname_check libsoup-3.0.so libsoup-3.0.so.0
    local lib="$DESTDIR$PREFIX/lib/libsoup-3.0.so.0"
    for n in libgio-2.0.so.0 libpsl.so.5 libnghttp2.so.14 libsqlite3.so.0; do
        needed_check "$lib" "$n"
    done
    resolve_all
    pc_check libsoup-3.0 "$VERSION"
}

# glib-networking — GIO's TLS module, on GnuTLS (nextbsd-gnustep-support's,
# with the /etc/ssl/certs trust store). No proxy modules.
build_glib_networking() {
    comp "glib-networking [meson cross]"
    fresh_dirs glib-networking
    fetch glib-networking
    meson_build \
        -Dgnutls=enabled -Dopenssl=disabled -Dlibproxy=disabled \
        -Dgnome_proxy=disabled -Denvironment_proxy=enabled -Dinstalled_tests=false
    stage glib-networking
    local mod="$DESTDIR$PREFIX/lib/gio/modules/libgiognutls.so"
    [ -f "$mod" ] || fail "the GnuTLS GIO module was not staged"
    needed_check "$mod" libgnutls.so.30
    resolve_all
}

# HarfBuzz — text shaping, with the ICU (libicucore) and FreeType backends
# WebKit uses.
build_harfbuzz() {
    comp "harfbuzz [meson cross]"
    fresh_dirs harfbuzz
    fetch harfbuzz
    meson_build \
        -Dicu=enabled -Dfreetype=enabled -Dglib=enabled -Dgobject=disabled \
        -Dcairo=disabled -Dchafa=disabled -Dgraphite2=disabled \
        -Dtests=disabled -Ddocs=disabled -Dintrospection=disabled \
        -Dutilities=disabled -Dbenchmark=disabled
    stage harfbuzz
    soname_check libharfbuzz.so libharfbuzz.so.0
    soname_check libharfbuzz-icu.so libharfbuzz-icu.so.0
    # userland's libicucore.so is a link to lib_FoundationICU.so, whose
    # name is the one recorded (nextbsd-userland#441).
    needed_check "$DESTDIR$PREFIX/lib/libharfbuzz-icu.so.0" '\(libicucore\|lib_FoundationICU\)\.so'
    needed_check "$DESTDIR$PREFIX/lib/libharfbuzz.so.0" libfreetype.so.6
    resolve_all
    pc_check harfbuzz "$VERSION"
    pc_check harfbuzz-icu "$VERSION"
}

# libwebp — WebP images. The libraries only.
build_libwebp() {
    comp "libwebp [cmake cross]"
    fresh_dirs libwebp
    fetch libwebp
    cmake_build \
        -DWEBP_BUILD_ANIM_UTILS=OFF -DWEBP_BUILD_CWEBP=OFF -DWEBP_BUILD_DWEBP=OFF \
        -DWEBP_BUILD_GIF2WEBP=OFF -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_VWEBP=OFF \
        -DWEBP_BUILD_WEBPINFO=OFF -DWEBP_BUILD_WEBPMUX=OFF -DWEBP_BUILD_EXTRAS=OFF \
        -DWEBP_BUILD_LIBWEBPMUX=ON
    rm -rf "$COMP_ROOT$PREFIX/share/WebP" "$COMP_ROOT$PREFIX/lib/cmake"
    stage libwebp
    soname_check libwebp.so libwebp.so.7
    soname_check libwebpdemux.so libwebpdemux.so.2
    soname_check libwebpmux.so libwebpmux.so.3
    soname_check libsharpyuv.so libsharpyuv.so.0
    resolve_all
    pc_check libwebp "$VERSION"
}

# libgpg-error — libgcrypt's error codes. The library, and gpgrt-config for
# builds of libgcrypt users; no other programs.
build_libgpg_error() {
    comp "libgpg-error [autotools cross]"
    fresh_dirs libgpg-error
    fetch libgpg-error
    autotools_build --disable-doc --disable-tests --disable-nls --disable-languages
    find "$COMP_ROOT$PREFIX/bin" -type f ! -name gpgrt-config ! -name gpg-error-config -delete
    rm -rf "$COMP_ROOT$PREFIX/share/libgpg-error" "$COMP_ROOT$PREFIX/share/common-lisp"
    stage libgpg-error
    soname_check libgpg-error.so libgpg-error.so.0
    resolve_all
    pc_check gpg-error "$VERSION"
}

# libgcrypt — WebKit's Web Crypto. The library and libgcrypt-config only.
# configure finds libgpg-error through gpgrt-config, which looks for
# <libdir>/pkgconfig/gpg-error.pc: it is pointed at the sysroot's
# libdata/pkgconfig, and it prefixes -I/-L with PKG_CONFIG_SYSROOT_DIR.
build_libgcrypt() {
    comp "libgcrypt [autotools cross]"
    fresh_dirs libgcrypt
    fetch libgcrypt
    local link="$SYSROOT$PREFIX/lib/pkgconfig"
    [ -e "$link" ] || ln -s ../libdata/pkgconfig "$link"
    ac_cv_path_GPGRT_CONFIG="$SYSROOT$PREFIX/bin/gpgrt-config" \
    autotools_build --disable-doc --with-libgpg-error-prefix="$SYSROOT$PREFIX" LIBS=-lpthread
    [ -L "$link" ] && rm "$link"
    find "$COMP_ROOT$PREFIX/bin" -type f ! -name libgcrypt-config -delete
    stage libgcrypt
    soname_check libgcrypt.so libgcrypt.so.20
    needed_check "$DESTDIR$PREFIX/lib/libgcrypt.so.20" libgpg-error.so.0
    resolve_all
    pc_check libgcrypt "$VERSION"
}

# libtasn1 — ASN.1 for WebKit's Web Crypto key import. The library only.
build_libtasn1() {
    comp "libtasn1 [autotools cross]"
    fresh_dirs libtasn1
    fetch libtasn1
    autotools_build --disable-doc --disable-valgrind-tests
    rm -rf "$COMP_ROOT$PREFIX/bin" "$COMP_ROOT$PREFIX/share/man/man1"
    stage libtasn1
    soname_check libtasn1.so libtasn1.so.6
    resolve_all
    pc_check libtasn1 "$VERSION"
}

# libogg and libvorbis — Vorbis audio in WebM and Ogg (GStreamer's vorbisdec).
build_libogg() {
    comp "libogg [autotools cross]"
    fresh_dirs libogg
    fetch libogg
    autotools_build
    stage libogg
    soname_check libogg.so libogg.so.0
    resolve_all
    pc_check ogg "$VERSION"
}

build_libvorbis() {
    comp "libvorbis [autotools cross]"
    fresh_dirs libvorbis
    fetch libvorbis
    autotools_build --disable-docs --disable-examples --disable-oggtest
    stage libvorbis
    soname_check libvorbis.so libvorbis.so.0
    soname_check libvorbisenc.so libvorbisenc.so.2
    soname_check libvorbisfile.so libvorbisfile.so.3
    resolve_all
    pc_check vorbis "$VERSION"
}

# libevent — libwebrtc's event loop (WebRTC, nextbsd/nextbsd#740). The
# libraries only; its CMake predates 3.5, which current CMake refuses
# without the policy floor.
build_libevent() {
    comp "libevent [cmake cross]"
    fresh_dirs libevent
    fetch libevent
    cmake_build -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DEVENT__LIBRARY_TYPE=SHARED \
        -DEVENT__DISABLE_TESTS=ON -DEVENT__DISABLE_SAMPLES=ON \
        -DEVENT__DISABLE_BENCHMARK=ON -DEVENT__DISABLE_REGRESS=ON \
        -DEVENT__DISABLE_OPENSSL=ON -DEVENT__DISABLE_MBEDTLS=ON
    rm -rf "$COMP_ROOT$PREFIX/bin" "$COMP_ROOT$PREFIX/lib/cmake"
    stage libevent
    soname_check libevent.so libevent-2.1.so.7
    soname_check libevent_core.so libevent_core-2.1.so.7
    soname_check libevent_pthreads.so libevent_pthreads-2.1.so.7
    resolve_all
    pc_check libevent "$VERSION"
}

# Opus — the voice codec libwebrtc links (WebRTC, nextbsd/nextbsd#740).
build_opus() {
    comp "opus [meson cross]"
    fresh_dirs opus
    fetch opus
    meson_build -Dtests=disabled -Ddocs=disabled -Dextra-programs=disabled
    stage opus
    soname_check libopus.so libopus.so.0
    resolve_all
    pc_check opus "$VERSION"
}

# GStreamer 1.28 — WebKit's media playback (video, Web Audio, MSE). Each
# module's GPL-licensed plugins stay off (upstream's -Dgpl default).
GST_COMMON=(-Dtests=disabled -Dexamples=disabled -Ddoc=disabled -Dnls=disabled)
# Mesa's GL, GLES and EGL headers are in /usr/X11/include. The GL library
# gets that from egl.pc and glesv2.pc, but its plugins and the other modules
# include <GLES3/gl3.h> through gstglfuncs.h without them, so the plugin
# modules are given the directory outright (as the XPS build was).
GST_GL_INC=(-Dc_args="-I$SYSROOT$X_PREFIX/include" -Dcpp_args="-I$SYSROOT$X_PREFIX/include")

build_gstreamer() {
    comp "gstreamer [meson cross]"
    host_glib_tools
    fresh_dirs gstreamer
    fetch gstreamer
    meson_build "${GST_COMMON[@]}" \
        -Dintrospection=disabled -Dlibunwind=disabled -Dlibdw=disabled \
        -Dbenchmarks=disabled -Dptp-helper=disabled -Dbash-completion=disabled \
        -Ddbghelp=disabled
    stage gstreamer
    soname_check libgstreamer-1.0.so libgstreamer-1.0.so.0
    soname_check libgstbase-1.0.so libgstbase-1.0.so.0
    test -x "$DESTDIR$PREFIX/libexec/gstreamer-1.0/gst-plugin-scanner" || fail "gst-plugin-scanner not staged"
    resolve_all
    pc_check gstreamer-1.0 "$VERSION"
}

# gst_plugins_check <module> <plugin...>: those plugins were staged.
gst_plugins_check() {
    local m="$1" p; shift
    for p in "$@"; do
        [ -f "$DESTDIR$PREFIX/lib/gstreamer-1.0/libgst$p.so" ] || fail "$m: plugin $p was not staged"
    done
    note "$m plugins ok: $*"
}

build_gst_plugins_base() {
    comp "gst-plugins-base [meson cross]"
    host_glib_tools
    fresh_dirs gst-plugins-base
    fetch gst-plugins-base
    meson_build "${GST_COMMON[@]}" "${GST_GL_INC[@]}" \
        -Dintrospection=disabled -Dorc=disabled \
        -Dx11=disabled -Dxvideo=disabled -Dxshm=disabled -Dxi=disabled \
        -Dalsa=disabled -Dcdparanoia=disabled -Dlibvisual=disabled \
        -Dpango=disabled -Dtremor=disabled -Dopus=disabled \
        -Dogg=enabled -Dvorbis=enabled \
        -Dgl=enabled -Dgl_api=gles2 -Dgl_platform=egl -Dgl_winsys=egl,surfaceless \
        -Dgl-graphene=disabled -Dgl-jpeg=disabled -Dgl-png=disabled
    stage gst-plugins-base
    local l
    for l in app audio video pbutils tag allocators gl riff rtp rtsp sdp fft; do
        soname_check "libgst$l-1.0.so" "libgst$l-1.0.so.0"
    done
    gst_plugins_check gst-plugins-base app audioconvert audioresample playback typefindfunctions \
        videoconvertscale volume ogg vorbis opengl
    resolve_all
    pc_check gstreamer-plugins-base-1.0 "$VERSION"
    pc_check gstreamer-gl-1.0 "$VERSION"
}

build_gst_plugins_good() {
    comp "gst-plugins-good [meson cross]"
    host_glib_tools
    fresh_dirs gst-plugins-good
    fetch gst-plugins-good
    meson_build "${GST_COMMON[@]}" "${GST_GL_INC[@]}" \
        -Dorc=disabled -Dv4l2=disabled -Dximagesrc=disabled -Dpulse=disabled \
        -Dqt5=disabled -Dqt6=disabled -Dgtk3=disabled -Djack=disabled \
        -Doss=enabled -Doss4=enabled -Dsoup=disabled \
        -Disomp4=enabled -Dmatroska=enabled -Dautodetect=enabled
    stage gst-plugins-good
    gst_plugins_check gst-plugins-good isomp4 matroska autodetect ossaudio oss4
    resolve_all
}

build_gst_plugins_bad() {
    comp "gst-plugins-bad [meson cross]"
    host_glib_tools
    fresh_dirs gst-plugins-bad
    fetch gst-plugins-bad
    meson_build "${GST_COMMON[@]}" "${GST_GL_INC[@]}" \
        -Dintrospection=disabled -Dorc=disabled \
        -Dx11=disabled -Dwayland=disabled -Dvulkan=disabled -Dva=disabled \
        -Dmsdk=disabled -Dqsv=disabled -Dgtk3=disabled \
        -Dvideoparsers=enabled
    stage gst-plugins-bad
    gst_plugins_check gst-plugins-bad videoparsersbad
    resolve_all
    pc_check gstreamer-codecparsers-1.0 "$VERSION"
}

# gst-libav — decoders from nextbsd-gnustep-support's FFmpeg 9 (H.264, HEVC,
# VP8/VP9, AAC, Opus and the rest of its LGPL decoder set).
build_gst_libav() {
    comp "gst-libav [meson cross]"
    host_glib_tools
    fresh_dirs gst-libav
    fetch gst-libav
    meson_build -Dtests=disabled -Ddoc=disabled "${GST_GL_INC[@]}"
    stage gst-libav
    gst_plugins_check gst-libav libav
    needed_check "$DESTDIR$PREFIX/lib/gstreamer-1.0/libgstlibav.so" libavcodec.so.63
    resolve_all
}

# gst-wsdisplay — NextBSD's screen for screen sharing (wsdisplaysrc and
# wsdisplaydeviceprovider), from this repository's own src/gst-wsdisplay. It
# links libWindowServerClient, which CI stages from nextbsd-desktop.
build_gst_wsdisplay() {
    comp "gst-wsdisplay [meson cross, src/gst-wsdisplay]"
    fresh_dirs gst-wsdisplay
    SRC_DIR="$ROOT/src/gst-wsdisplay"
    [ -f "$SYSROOT/usr/include/WindowServer/WSClient.h" ] || fail "gst-wsdisplay: no WindowServer headers in the sysroot (stage nextbsd-desktop's)"
    meson_build
    stage gst-wsdisplay
    gst_plugins_check gst-wsdisplay wsdisplay
    needed_check "$DESTDIR$PREFIX/lib/gstreamer-1.0/libgstwsdisplay.so" libWindowServerClient.so.1
    resolve_all
}

# gst-camerad — NextBSD's cameras for getUserMedia (camerasrc and
# cameradeviceprovider), from this repository's own src/gst-camerad. It links
# libCameraClient, camerad's client library, which comes with
# nextbsd-userland's artifact.
build_gst_camerad() {
    comp "gst-camerad [meson cross, src/gst-camerad]"
    fresh_dirs gst-camerad
    SRC_DIR="$ROOT/src/gst-camerad"
    [ -f "$SYSROOT/usr/include/CameraClient/CameraClient.h" ] || fail "gst-camerad: no CameraClient header in the sysroot (stage nextbsd-userland's)"
    meson_build
    stage gst-camerad
    gst_plugins_check gst-camerad camerad
    needed_check "$DESTDIR$PREFIX/lib/gstreamer-1.0/libgstcamerad.so" libCameraClient.so.1
    resolve_all
}

# =============================================================================
# driver
# =============================================================================
# Add a component: pin it in sources.lock, write build_<name>() above (hyphens
# in the name become underscores in the function), put its patches, if any, in
# patches/<name>/ with a series file, and append <name> here in build order.
# (proxy-libintl is pinned but built inside glib.)
COMPONENTS="pcre2 glib libpsl nghttp2 libsoup glib-networking harfbuzz libwebp libgpg-error libgcrypt libtasn1 libogg libvorbis libevent opus gstreamer gst-plugins-base gst-plugins-good gst-plugins-bad gst-libav gst-wsdisplay gst-camerad"

if [ $# -gt 0 ]; then
    for c in "$@"; do
        case " $COMPONENTS " in
            *" $c "*) ;;
            *) fail "unknown component '$c' (known: $COMPONENTS)" ;;
        esac
    done
    COMPONENTS="$*"
fi

echo "nextbsd-webkit-support: building [$COMPONENTS] for $T/$TA into $DESTDIR ($PREFIX)"
mkdir -p "$DESTDIR" "$BUILD"
base_list
for c in $COMPONENTS; do
    "build_$(printf '%s' "$c" | tr - _)"
done

echo
echo "==> staged into $DESTDIR:"
( cd "$DESTDIR" && find . ! -type d | sort | sed 's#^\.##' )
