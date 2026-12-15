#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "$0")/.." && pwd)
ardupilot=${1:-"$repo_root/build/ardupilot"}
if [[ -f "$HOME/venv-ardupilot/bin/activate" ]]; then
    # shellcheck disable=SC1091
    source "$HOME/venv-ardupilot/bin/activate"
fi
if [[ ! -x "$ardupilot/build/sitl/bin/arducopter" ]]; then
    echo "Build ArduPilot SITL first (tests/run_ardupilot_mavlink_test.sh)." >&2
    exit 1
fi
if [[ -z "${CAMERA_GIMBAL_SITL_PYTHON:-}" && -x "$repo_root/build/terrain-venv/bin/python" ]]; then
    export CAMERA_GIMBAL_SITL_PYTHON="$repo_root/build/terrain-venv/bin/python"
fi
make -C "$repo_root" sitl CAMERA=a8
export MAVLINK20=1
python3 "$repo_root/tests/test_ardupilot_optical_flow.py" \
    --arducopter "$ardupilot/build/sitl/bin/arducopter" \
    --output "$repo_root/build/optical-flow-test"
