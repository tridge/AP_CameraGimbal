#!/bin/sh
# arm.sh FIXTURE.cpp OUT.elf
set -e; M=$(cd "$(dirname "$0")/.." && pwd); A=/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-; d=$(mktemp -d)
F="-mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard -Os -g -ffreestanding -ffunction-sections -fdata-sections"; X="-std=gnu++17 -fno-exceptions -fno-rtti -fno-math-errno -DGIMBAL_ALGORITHM_PID_VOLTAGE"
${A}gcc -std=c11 $F -c $M/axis_pid.c -o $d/a.o
for u in kinematics imu estimator sensor_guard vehicle_aid stabiliser controller monitor pid_voltage profile trajectory pointing; do ${A}g++ $X $F -c $M/core/$u.cpp -o $d/$u.o; done
${A}g++ $X $F -c $M/boards/sim_a8_voltage/profile.cpp -o $d/p.o; ${A}g++ $X $F -I$M/tests -c $1 -o $d/f.o
${A}g++ $F -nostartfiles --specs=nosys.specs --specs=nano.specs -Wl,--gc-sections -Wl,-n -T $M/tests/link_fixture.ld $d/*.o -lm -o $2; rm -r $d
