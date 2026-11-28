#!/bin/sh
# Perl, Python 3 and Ruby (nextbsd-webkit-support#1). Perl's Configure
# doesn't know NextBSD, so it gets FreeBSD's hints (osname=freebsd).
set -e
J=16; P=/usr/local; S=/root/wk/src; B=/root/wk/build
cd $B
step() { echo "=== $1 $(date +%T)"; }
# step python (built)
step ruby; rm -rf ruby-3.3.9; tar xf $S/ruby-3.3.9.tar.gz; cd ruby-3.3.9
./configure --build=x86_64-unknown-freebsd15.1 --prefix=$P CC=clang CXX=clang++ --disable-install-doc --with-libyaml-dir=/usr/local > ../ruby-configure.log 2>&1
gmake -j$J > ../ruby-make.log 2>&1; gmake install > ../ruby-install.log 2>&1; cd $B
step done
