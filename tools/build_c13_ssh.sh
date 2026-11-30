#!/bin/sh
# Build the two SSH programs against the camera's ARM uClibc runtime.
set -eu
out=$1
cross=$2
mkdir -p "$out"
out=$(cd "$out" && pwd)
configuration="$(sha256sum "$0") $cross $("${cross}gcc" -dumpversion)"
work=$out/ssh
mkdir -p "$work"
cd "$work"
if [ -x "$out/dropbear" ] && [ -x "$out/dropbearkey" ] &&
    [ -f configuration ] && [ "$(cat configuration)" = "$configuration" ]; then
    exit 0
fi
archive=dropbear-2026.94.tar.bz2
hash=e098034a843699200c8c977a991fff73159735bf795d5f72ef672c41a6b1ae81
if [ ! -f "$archive" ]; then
    curl --fail --location --retry 3 "https://matt.ucc.asn.au/dropbear/releases/$archive" -o "$archive.tmp"
    printf '%s  %s\n' "$hash" "$archive.tmp" | sha256sum -c -
    mv "$archive.tmp" "$archive"
fi
printf '%s  %s\n' "$hash" "$archive" | sha256sum -c -
build=$(mktemp -d "$work/build.XXXXXX")
trap 'rm -rf "$build"' EXIT
tar -xjf "$archive" -C "$build"
cd "$build/dropbear-2026.94"
printf '%s\n' '#define DROPBEAR_SVR_PASSWORD_AUTH 1' '#define DROPBEAR_SVR_PAM_AUTH 0' > localoptions.h
CC="${cross}gcc" CFLAGS=-Os ./configure --host="$("${cross}gcc" -dumpmachine)" \
    --disable-zlib --disable-lastlog --disable-utmp --disable-utmpx --disable-wtmp --disable-wtmpx \
    --disable-loginfunc --enable-bundled-libtom
make PROGRAMS='dropbear dropbearkey'
for program in dropbear dropbearkey; do
    "${cross}strip" -o "$out/$program" "$program"
done
printf '%s\n' "$configuration" >"$work/configuration"
