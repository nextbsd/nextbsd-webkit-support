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

The packaged version (pinned sources with SHA-256, a package for amd64 and
arm64, and CI) is next. See the tickets:

- [#1](https://github.com/nextbsd/nextbsd-webkit-support/issues/1) build tools: ninja, gperf, unifdef, Ruby, Python 3, Perl, meson, flex, bison
- [#2](https://github.com/nextbsd/nextbsd-webkit-support/issues/2) teaching CMake, config.guess, Perl and Python about NextBSD
- [#3](https://github.com/nextbsd/nextbsd-webkit-support/issues/3) the libraries: GLib, libsoup3, HarfBuzz, GStreamer 1.28, libxml2 2.13, ...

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
