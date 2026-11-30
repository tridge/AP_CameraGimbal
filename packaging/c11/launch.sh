#!/bin/sh
export CAMERA_APP_UART=/dev/ttyS2
export CAMERA_APP_CONFIG=/mnt/app/ap/camera.ini
export CAMERA_APP_CAPTURE_ROOT=/mnt/sd/DCIM/capture
export CAMERA_APP_RECORD_ROOT=/mnt/sd/DCIM/record
export CAMERA_APP_LOG_ROOT=/mnt/sd/DCIM/logs
export CAMERA_APP_READY_PATH=/tmp/camera-app.ready
export CAMERA_APP_RTSP_PORT=554
# The vendor process owns the sensor until the application slot starts.
killall -9 sky_ipc 2>/dev/null
# On 0.3.6 sky_ipc leaves its RTSP listening socket open in the FTP helper.
# Relaunch just that helper with its original argument vector and clean fds.
ftp=$(netstat -lntp 2>/dev/null | awk '$4 ~ /:554$/ && $7 ~ /\/tcpsvd$/ {split($7,p,"/"); print p[1]; exit}')
if [ -n "$ftp" ] && cp "/proc/$ftp/cmdline" /tmp/c11-ftp.args; then
    kill "$ftp"
    sleep 1
    xargs -0 </tmp/c11-ftp.args sh -c 'exec "$@"' sh >/dev/null 2>&1 &
fi
camera=
web=
stop() {
    [ -z "$web" ] || kill -TERM "$web" 2>/dev/null
    [ -z "$camera" ] || kill -TERM "$camera" 2>/dev/null
    # Bounded single wait so the supervisor's own stop deadline never fires mid-cleanup.
    for _ in $(seq 1 10); do
        alive=
        for pid in "$web" "$camera"; do
            [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null && alive=1
        done
        [ -n "$alive" ] || break
        sleep 1
    done
    for pid in "$web" "$camera"; do
        [ -n "$pid" ] || continue
        kill -KILL "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
    done
}
trap 'stop; exit 0' TERM INT
start_camera() {
    if [ -f /tmp/camera-app.request ]; then
        cp /tmp/camera-app.request /tmp/camera-app.started.new &&
            mv /tmp/camera-app.started.new /tmp/camera-app.started
    fi
    ./camera-app >/tmp/camera-app.log 2>&1 &
    camera=$!
}
start_camera
# Earlier supervisors confirm a trial as soon as the web listener answers.
# Expose that listener only after this slot's own camera process reports ready.
case "$PWD" in
    */a|*/b)
        until grep -qx "pid=$camera" "$CAMERA_APP_READY_PATH" 2>/dev/null; do
            kill -0 "$camera" 2>/dev/null || exit 1
            sleep 0.1
        done ;;
esac
./c11-web &
web=$!
while kill -0 "$web" 2>/dev/null; do
    sleep 3
    if ! kill -0 "$camera" 2>/dev/null; then
        wait "$camera"
        mv -f /tmp/camera-app.log /tmp/camera-app.log.1
        start_camera
    fi
done
stop
