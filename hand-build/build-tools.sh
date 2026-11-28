#!/bin/sh
# Hand build of WebKit's build tools on the XPS (nextbsd-webkit-support#1).
set -e
J=16; P=/usr/local; S=/root/wk/src; B=/root/wk/build
mkdir -p $B; cd $B
step() { echo "=== $1 $(date +%T)"; }
step ninja; tar xf $S/ninja-1.12.1.tar.gz; cd ninja-1.12.1; cmake -S . -B b -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DCMAKE_INSTALL_PREFIX=$P >/dev/null; cmake --build b -j$J >/dev/null; cmake --install b >/dev/null; cd $B
step gperf; tar xf $S/gperf-3.1.tar.gz; cd gperf-3.1; ./configure --prefix=$P CXXFLAGS="-O2 -std=c++14" >/dev/null; gmake -j$J >/dev/null; gmake install >/dev/null; cd $B
step unifdef; tar xf $S/unifdef-2.12.tar.xz; cd unifdef-2.12; gmake -j$J prefix=$P >/dev/null; gmake install prefix=$P >/dev/null; cd $B
step perl; tar xf $S/perl-5.40.2.tar.gz; cd perl-5.40.2; sh Configure -des -Dprefix=$P -Dcc=clang -Dusethreads -Dman1dir=none -Dman3dir=none >/dev/null; gmake -j$J >/dev/null; gmake install >/dev/null; cd $B
step python; tar xf $S/Python-3.12.12.tar.xz; cd Python-3.12.12; ./configure --prefix=$P CC=clang CXX=clang++ --enable-shared LDFLAGS="-Wl,-rpath,$P/lib" >/dev/null; gmake -j$J >/dev/null; gmake install >/dev/null; cd $B
step ruby; tar xf $S/ruby-3.3.9.tar.gz; cd ruby-3.3.9; ./configure --prefix=$P CC=clang CXX=clang++ --disable-install-doc >/dev/null; gmake -j$J >/dev/null; gmake install >/dev/null; cd $B
step done
