#!/bin/bash
# Build and run the protocol tests. Independent parts run in parallel, and every part
# must pass. A missing prerequisite reports BLOCKED and exits with 3, never as a pass.
set -u
cd "$(dirname "$0")/../.."
build=${BUILD:-build/gimbal_mcu/protocols}
arm=${ARM_PREFIX:-/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-}
rounds=${FUZZ_ROUNDS:-1000000}
warnings="-std=gnu++17 -Wall -Wextra -Wshadow -Werror -fno-exceptions -fno-rtti -Iinclude"
checked="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all"
mkdir -p "$build" || exit 1

blocked=0
need() { [ "$1" "$2" ] || { echo "BLOCKED: missing $2"; blocked=3; }; }
need -f gimbal_mcu/core/controller.h
need -f gimbal_mcu/boards/sim_a8/profile.cpp
need -x "${arm}g++"
command -v "${CXX:-g++}" >/dev/null || { echo "BLOCKED: missing host compiler"; blocked=3; }
[ $blocked -eq 0 ] || exit $blocked

host() {  # output, flags, sources
    local output=$1 flags=$2; shift 2
    ${CXX:-g++} $warnings $flags "$@" -o "$build/$output" -lm
}

embedded() {
    local file object
    for file in gimbal_mcu/protocols/*.cpp; do
        object=$build/$(basename "$file" .cpp).o
        "${arm}g++" $warnings -Wconversion -Os -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 \
            -mfloat-abi=hard -ffunction-sections -fdata-sections -Wdouble-promotion -c "$file" -o "$object" || return 1
        if "${arm}nm" -C -u "$object" | grep -E 'operator (new|delete)|malloc|free|__cxa|__aeabi_d|std::'; then
            echo "FAIL $file needs a symbol the firmware must not use"
            return 1
        fi
    done
    "${arm}size" -t "$build"/{wire,frames,a8_units,mavlink_device,link}.o
    echo "PASS Cortex-M4F build"
}

# The adapter runs against the real controller, never a copy or a stub.
adapter() {
    ${CC:-gcc} -std=c11 -O1 -c gimbal_mcu/axis_pid.c -o "$build/axis_pid.o" &&
        host test_adapter "$checked -DGIMBAL_ALGORITHM_PID_MIN" gimbal_mcu/tests/test_protocol_adapter.cpp \
            gimbal_mcu/protocols/*.cpp gimbal_mcu/core/*.cpp gimbal_mcu/boards/sim_a8/profile.cpp "$build/axis_pid.o" &&
        "$build/test_adapter"
}

behaviour() {
    host test_protocols "$checked" gimbal_mcu/tests/test_protocols.cpp gimbal_mcu/protocols/*.cpp &&
        "$build/test_protocols"
}

fuzz() {
    host fuzz_protocols "$checked" gimbal_mcu/tests/fuzz_protocols.cpp gimbal_mcu/protocols/*.cpp || return 1
    local seed result=0 jobs=()
    for seed in 1 2 3 4; do
        "$build/fuzz_protocols" $seed "$rounds" & jobs+=($!)
    done
    for seed in "${jobs[@]}"; do wait "$seed" || result=1; done
    return $result
}

status=0
parts=(behaviour embedded adapter fuzz)
pids=()
for part in "${parts[@]}"; do
    $part >"$build/$part.log" 2>&1 & pids+=($!)
done
for i in "${!parts[@]}"; do
    wait "${pids[$i]}" || { status=1; echo "FAIL ${parts[$i]}"; }
    cat "$build/${parts[$i]}.log"
done
exit $status
