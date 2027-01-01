#!/bin/sh
# build.sh SOURCE OUTPUT [extra flags]; MCU may point at a mutated copy
set -e
here=$(cd "$(dirname "$0")" && pwd); mcu=${MCU:-$here/..}
src=$1; out=$2; shift 2
units="kinematics imu estimator sensor_guard vehicle_aid stabiliser controller monitor pid_voltage profile trajectory pointing"
list=""; for u in $units; do list="$list $mcu/core/$u.cpp"; done
g++ -O2 -w -DGIMBAL_ALGORITHM_PID_VOLTAGE -x c "$mcu/axis_pid.c" -x c++ $list "$mcu/boards/sim_a8_voltage/profile.cpp" "$src" "$@" -lm -o "$out"
