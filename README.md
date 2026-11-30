# nextbsd-webkit-support

WebKit's build tools and libraries for NextBSD: what NextBSD needs to build
and run WebKit (WPE with the GNUstep API layer) and the browser, for E52,
the web browser for 27.0 ([nextbsd/nextbsd#740](https://github.com/nextbsd/nextbsd/issues/740)).

## Status (2026-11-28)

Everything below was built by hand on an XPS 9320 running NextBSD 27.0.0
(201), into `/usr/local`, with the scripts in [`hand-build/`](hand-build).
With them, WebKit from [nextbsd/WebKit](https://github.com/nextbsd/WebKit)'s
`gnustep` branch builds natively, and the browser runs on the NextBSD
desktop. It browses HTTPS sites (Wikipedia, DuckDuckGo, YouTube), follows
links, scrolls, and plays MP4 and WebM video and YouTube.

The libraries now build in CI (below). See the tickets:

- [#1](https://github.com/nextbsd/nextbsd-webkit-support/issues/1) build tools: ninja, gperf, unifdef, Ruby, Python 3, Perl, meson, flex, bison
- [#2](https://github.com/nextbsd/nextbsd-webkit-support/issues/2) teaching CMake, config.guess, Perl and Python about NextBSD
- [#3](https://github.com/nextbsd/nextbsd-webkit-support/issues/3) the libraries: GLib, libsoup3, HarfBuzz, GStreamer 1.28, libxml2 2.13, ...

## CI build

[`build-webkit-support.sh`](build-webkit-support.sh) cross-builds the
libraries for amd64 and arm64 from the pinned tarballs in
[`sources.lock`](sources.lock) into `/usr`, in the nextbsd-toolchain
container, the same way nextbsd-gnustep-support does. The sysroot is the
`continuous` base plus userland, displayserver-support, xlibs, Mesa and
gnustep-support. The [workflow](.github/workflows/build.yml) builds pull
requests, and a push to `main` publishes `nextbsd-webkit-support-<arch>.tar.gz`
to the `continuous` release.

| Group | Libraries |
|---|---|
| GLib and networking | PCRE2, GLib 2.84 (with its stub libintl), libpsl, nghttp2, libsoup 3.6, glib-networking (GnuTLS) |
| Text, images, crypto | HarfBuzz (ICU and FreeType), libwebp, libgpg-error, libgcrypt, libtasn1 |
| Media | libogg, libvorbis, GStreamer 1.28.9 with base (GL on EGL/GLES), good, bad and libav (FFmpeg 9) |
| WebRTC | libevent 2.1.12, Opus 1.5.2 (WebKit's in-tree libwebrtc takes them from the system) |
| Screen sharing | gst-wsdisplay, this repository's own (`src/gst-wsdisplay`): the screen from WindowServer's capture streams. CI stages WindowServer's client headers and library from nextbsd-desktop to build it |
| Cameras | gst-camerad, this repository's own (`src/gst-camerad`): `camerasrc` and a device provider for the cameras camerad has (nextbsd/nextbsd#657), so WebKit finds them for `getUserMedia`. It links libCameraClient from nextbsd-userland |

libxml2 2.13 and libxslt 1.1.43 come from nextbsd-userland, which ships the
system copies. The build tools (#1) aren't in the CI build yet.

## hand-build/

| Script | What it does |
|---|---|
| `build-tools.sh`, `build-tools2.sh` | ninja, gperf, unifdef, then Perl, Python 3 and Ruby, with the settings NextBSD needs (see #1 and #2) |
| `build-deps.sh name...` | Each library by name, in dependency order (see #3) |
| `webkit-configure.sh` | WebKit's CMake configure: gnustep-browser's README §1.10 flags, adjusted for NextBSD |
| `webkit-build.sh` | `ninja` for WebKit |
| `run-as-session.sh cmd...` | Runs a command as the desktop user with Workspace's environment and the `/usr/local` library paths (NextBSD has no ld hints for `/usr/local/lib` yet) |

They expect sources in `/root/wk/src` and build in `/root/wk/build`. They're
a record of what worked, not the packaging.
