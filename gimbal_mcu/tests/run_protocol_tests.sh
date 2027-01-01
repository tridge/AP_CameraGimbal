#!/bin/bash
# Build and run the protocol tests. Independent parts run in parallel, and every part
# must pass. A missing prerequisite reports BLOCKED and exits with 3, never as a pass.
set -u -o pipefail
cd "$(dirname "$0")/../.."
build=${BUILD:-build/gimbal_mcu/protocols}
arm=${ARM_PREFIX:-/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-}
rounds=${FUZZ_ROUNDS:-1000000}
warnings="-std=gnu++17 -Wall -Wextra -Wshadow -Werror -fno-exceptions -fno-rtti -Iinclude"
checked="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all"
algorithm=-DGIMBAL_ALGORITHM_PID_MIN
mkdir -p "$build" || exit 1

blocked=0
need() { [ "$1" "$2" ] || { echo "BLOCKED: missing $2"; blocked=3; }; }
need -f gimbal_mcu/core/controller.h
need -f gimbal_mcu/boards/sim_a8/profile.cpp
need -f camera_app/src/backends/siyi/control.cpp
need -x "${arm}g++"
command -v "${CXX:-g++}" >/dev/null || { echo "BLOCKED: missing host compiler"; blocked=3; }
[ $blocked -eq 0 ] || exit $blocked

# Every host program links the whole protocol layer and the real controller, never a stub.
${CC:-gcc} -std=c11 -O1 -c gimbal_mcu/axis_pid.c -o "$build/axis_pid.o" || exit 1
host() {  # output, test sources and flags
    local output=$1; shift
    ${CXX:-g++} $warnings $checked $algorithm "$@" gimbal_mcu/protocols/*.cpp gimbal_mcu/core/*.cpp \
        gimbal_mcu/boards/sim_a8/profile.cpp "$build/axis_pid.o" -o "$build/$output" -lm
}

embedded() {
    local file object
    for file in gimbal_mcu/protocols/*.cpp; do
        object=$build/$(basename "$file" .cpp).o
        "${arm}g++" $warnings $algorithm -Wconversion -Os -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 \
            -mfloat-abi=hard -ffunction-sections -fdata-sections -Wdouble-promotion -c "$file" -o "$object" || return 1
        if "${arm}nm" -C -u "$object" | grep -E 'operator (new|delete)|malloc|free|__cxa|__aeabi_d|std::'; then
            echo "FAIL $file needs a symbol the firmware must not use"
            return 1
        fi
    done
    "${arm}size" -t "$build"/{wire,frames,a8_units,mavlink_device,link,core_settings}.o
    echo "PASS Cortex-M4F build"
}

adapter() {
    host test_adapter gimbal_mcu/tests/test_protocol_adapter.cpp && "$build/test_adapter"
}

behaviour() {
    host test_protocols gimbal_mcu/tests/test_protocols.cpp && "$build/test_protocols"
}

# The real camera application backend on a pseudo-terminal, against the real MCU code.
linux_pair() {
    MT11_VERSION=v1.4.7 python3 -B tools/write_build_version.py "$build/binlog_version.h" &&
    host test_linux_pair -Icamera_app/include -I"$build" -DAPCAM_TARGET=APCAM_TARGET_A8 -Wno-missing-field-initializers \
        gimbal_mcu/tests/test_linux_pair.cpp camera_app/src/backends/siyi/control.cpp \
        camera_app/src/protocol/siyi.cpp camera_app/src/protocol/private_uart.cpp &&
        "$build/test_linux_pair" &&
        "$build/test_linux_pair" --settings | python3 -B gimbal_mcu/tests/check_sim_settings.py
}

fuzz() {
    host fuzz_protocols gimbal_mcu/tests/fuzz_protocols.cpp || return 1
    local seed result=0 jobs=()
    for seed in 1 2 3 4; do
        "$build/fuzz_protocols" $seed "$rounds" & jobs+=($!)
    done
    for seed in "${jobs[@]}"; do wait "$seed" || result=1; done
    return $result
}

status=0
parts=(behaviour embedded adapter linux_pair fuzz)
pids=()
for part in "${parts[@]}"; do
    $part >"$build/$part.log" 2>&1 & pids+=($!)
done
for i in "${!parts[@]}"; do
    wait "${pids[$i]}" || { status=1; echo "FAIL ${parts[$i]}"; }
    cat "$build/${parts[$i]}.log"
done
exit $status
