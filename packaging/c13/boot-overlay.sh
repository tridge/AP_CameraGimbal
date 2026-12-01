#!/bin/sh
# Called once per boot, immediately after the factory launcher starts telnet.
set -eu
store=/oem/apcam-update
export LD_LIBRARY_PATH=/usr/lib:/oem/usr/lib:/oem/lib
grep -Eq '"HARDWAREVER"[[:space:]]*:[[:space:]]*"1\.0\.0"' /oem/usr/etc/options.cfg || exit 1
sh "$store/S99apcam" ssh </dev/null >/dev/null 2>&1 &
[ ! -e /run/apcam ] || exit 1
prepare() {
    tree=$(mktemp -d /run/c13-app.XXXXXX) || return 1
    if (cd "$tree" && "$store/c13-overlay" unpack "$1" && LD_BIND_NOW=1 ./camera-app --help >/dev/null 2>&1); then
        ln -s "$tree" /run/apcam && return 0
    fi
    rm -rf "$tree"
    return 1
}
trial=false
# 'trial' surviving a reboot is an unconfirmed candidate. Use the known-good
# application; the incomplete trial can be overwritten by a later update.
if [ -f "$store/pending.c13" ] && mv -f "$store/pending.c13" "$store/trial.c13"; then
    sync
    if prepare "$store/trial.c13"; then trial=true; fi
fi
# Exit 2: nothing was started, so the launcher falls back to the factory application.
if ! "$trial"; then prepare "$store/active.c13" || exit 2; fi
(umask 077 && mkdir -p /oem/apcam-settings)
# Stock /etc/resolv.conf points into tmpfs. Preserve any resolver provided by
# the base OS; static camera networks can provision one alongside camera.ini.
if [ -s /oem/apcam-settings/resolv.conf ] && [ ! -e /tmp/resolv.conf ]; then
    (set -C; cat /oem/apcam-settings/resolv.conf > /tmp/resolv.conf) || echo "C13 resolver setup failed" >&2
fi
export CAMERA_APP_CONFIG=/oem/apcam-settings/camera.ini
sh "$store/S99apcam" thermal /run/apcam || echo "C13 thermal startup failed" >&2
/sbin/start-stop-daemon -S -o -b -x "$(readlink -f /run/apcam/camera-app)"
sh "$store/S99apcam" services
if "$trial"; then
    : >/run/apcam-trial
else
    # A previous trial was never accepted. The working version is running again.
    rm -f "$store/trial.c13"
fi
: >/run/apcam-overlay
