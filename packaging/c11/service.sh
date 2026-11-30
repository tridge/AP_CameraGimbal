#!/bin/sh
# Check the bundle checksum before extraction.
# SD can appear after the stock application starts. The flash copy serves recovery.
set -u
app=/mnt/app/ap
sd=/mnt/sd
ram=/tmp/c11-release
pending=$sd/c11-pending.apbundle
exec 9>/tmp/c11-service.lock
flock -n 9 || exit 0
umask 077
mkdir -p "$ram" || exit 1
grep -qs " $ram tmpfs " /proc/mounts ||
    mount -t tmpfs -o mode=0700,size=48m,nodev,nosuid tmpfs "$ram" || exit 1
active=$(cat "$app/active" 2>/dev/null)
case "$active" in a|b) ;; *) active=boot ;; esac
running=
pid=
stop_web() {
    if [ -n "$pid" ]; then
        kill -TERM "$pid" 2>/dev/null
        for _ in $(seq 1 15); do
            kill -0 "$pid" 2>/dev/null || break
            sleep 1
        done
        kill -KILL "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
        pid=
    fi
}
trap 'stop_web; exit 0' TERM INT
prepare() {
    # Callers pass only the fixed slot names below.
    dir=$ram/$1
    mkdir -p "$dir" || return 1
    "$app/c11-unpack" "$2" "$ram/verified.tgz" || return 1
    rm -rf "$dir"
    mkdir "$dir" && tar -xzf "$ram/verified.tgz" -C "$dir"
    status=$?
    rm -f "$ram/verified.tgz"
    [ "$status" = 0 ] && [ -x "$dir/c11-web" ] && [ -s "$dir/VERSION" ] &&
        [ -f "$dir/webroot/login-form.html" ]
}
camera_ready() {
    camera_pid=$(sed -n 's/^pid=//p' /tmp/camera-app.ready 2>/dev/null)
    case "$camera_pid" in ''|*[!0-9]*) return 1 ;; esac
    [ "$(readlink "/proc/$camera_pid/exe")" = "$1/camera-app" ]
}
launch() {
    dir=$ram/$1
    stop_web
    (
        cd "$dir" || exit 1
        export CAMERA_APP_WEBROOT="$dir/webroot"
        C11_RELEASE=$(cat VERSION)
        export C11_RELEASE
        if [ -x ./launch.sh ]; then exec ./launch.sh; fi
        exec ./c11-web
    ) 9>&- </dev/null >>/tmp/c11-web.log 2>&1 &
    pid=$!
    attempt=0
    while [ "$attempt" -lt 15 ]; do
        attempt=$((attempt + 1))
        sleep 1
        kill -0 "$pid" 2>/dev/null || break
        if { [ "$1" = boot ] || camera_ready "$dir"; } &&
           wget -q -T 2 -O /dev/null http://127.0.0.1/style.css; then
            # The SD records and flash recovery remain available for rollback.
            for slot in a b boot; do
                [ "$slot" = "$1" ] || rm -rf "$ram/$slot"
            done
            running=$1
            return 0
        fi
    done
    stop_web
    return 1
}
restore() {
    if [ "$active" != boot ] && prepare "$active" "$sd/c11-slot-$active.bundle" &&
        launch "$active"; then return 0; fi
    prepare boot "$app/recovery.bundle" && launch boot
}
while :; do
    if [ -z "$pid" ] || ! kill -0 "$pid" 2>/dev/null; then
        restore || { sleep 3; continue; }
    fi
    sleep 2
    grep -qs " $sd vfat " /proc/mounts || continue
    if [ "$running" = boot ] && [ "$active" != boot ]; then
        if prepare "$active" "$sd/c11-slot-$active.bundle" && launch "$active"; then :
        else
            # Persist the demotion to flash before reusing a slot: on power loss
            # we must fall to recovery, not a slot the next upload may overwrite.
            if printf '%s\n' boot >"$app/active.new" && mv "$app/active.new" "$app/active"; then
                sync
                active=boot
            fi
            restore || continue
        fi
    fi
    [ -f "$pending" ] || continue
    next=a
    [ "$active" != a ] || next=b
    # Wait for the web worker to finish its response and release the upload lock.
    (flock -x 8 && mv -f "$pending" "$sd/c11-slot-$next.bundle") 8>/tmp/c11-web-upgrade.lock || continue
    # A failed verification or extraction leaves the current release running.
    if ! prepare "$next" "$sd/c11-slot-$next.bundle"; then
        echo "Could not prepare update in slot $next"
        continue
    fi
    if launch "$next"; then
        sync
        if printf '%s\n' "$next" >"$app/active.new" && mv "$app/active.new" "$app/active"; then
            sync
            active=$next
            echo "Activated slot $active"
            continue
        fi
    fi
    echo "Update failed, restoring confirmed release"
    stop_web
    restore || continue
done
