#!/bin/sh
# build.sh SOURCE OUTPUT [extra flags]; MCU may point at a mutated copy
set -e
here=$(cd "$(dirname "$0")" && pwd); mcu=${MCU:-$here/..}
src=$1; out=$2; shift 2
units="kinematics imu estimator sensor_guard vehicle_aid stabiliser controller monitor pid_voltage profile trajectory pointing"
algorithm=VOLTAGE; board=sim_a8_voltage
case $src in *healthy_start.cpp) units="controller monitor pid_min profile trajectory"; algorithm=MIN; board=sim_a8;; esac
list=""; for u in $units; do list="$list $mcu/core/$u.cpp"; done
g++ -O2 -w -DGIMBAL_ALGORITHM_PID_$algorithm -x c "$mcu/axis_pid.c" -x c++ $list "$mcu/boards/$board/profile.cpp" "$src" "$@" -lm -o "$out"
