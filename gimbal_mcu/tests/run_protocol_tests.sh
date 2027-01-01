#!/bin/bash
# Build and run the protocol tests. Independent parts run in parallel, and every part
# must pass. GIMBAL_CORE points at a tree holding core/, hal/ and boards/ for the adapter.
set -u
cd "$(dirname "$0")/../.."
build=${BUILD:-build/gimbal_mcu/protocols}
core=${GIMBAL_CORE:-gimbal_mcu}
arm=${ARM_PREFIX:-/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-}
rounds=${FUZZ_ROUNDS:-1000000}
warnings="-std=gnu++17 -Wall -Wextra -Wshadow -Werror -fno-exceptions -fno-rtti -Iinclude"
checked="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all"
mkdir -p "$build" || exit 1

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

adapter() {
    if [ ! -f "$core/core/controller.h" ]; then
        echo "SKIP adapter: no controller core at $core (set GIMBAL_CORE)"
        return 0
    fi
    # The adapter includes ../core, so assemble both layers in one scratch tree.
    local tree=$build/tree
    rm -rf "$tree" && mkdir -p "$tree" &&
        cp -r "$core/core" "$core/boards" "$core"/axis_pid.[ch] gimbal_mcu/protocols gimbal_mcu/tests "$tree/" &&
        ${CC:-gcc} -std=c11 -O1 -c "$tree/axis_pid.c" -o "$tree/axis_pid.o" &&
        host test_adapter "$checked -DGIMBAL_ALGORITHM_PID_MIN" "$tree/tests/test_protocol_adapter.cpp" "$tree"/protocols/*.cpp \
            "$tree"/core/*.cpp "$tree/boards/sim_a8/profile.cpp" "$tree/axis_pid.o" &&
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
