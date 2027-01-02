#!/bin/bash
# SPDX-License-Identifier: MIT
# Isolated PipeWire server, synthetic source, no session/device inspection.
set -euo pipefail
filter=$1
fixture=$2
work=$3
framing_plugin=${4:-}
mkdir -p "$work/runtime" "$work/config/aurora-camera-denoise";chmod 700 "$work/runtime"
# The same result on every host, also on a Mac whose board has framing.
printf '[denoise]\nframing-supported = false\n' > "$work/config/aurora-camera-denoise/denoise.conf"
export LC_ALL=C XDG_CONFIG_HOME="$work/config"
# The private runtime directory isolates the standard core/socket name.
export XDG_RUNTIME_DIR="$work/runtime" PIPEWIRE_RUNTIME_DIR="$work/runtime" PIPEWIRE_REMOTE=pipewire-0
pids=()
cleanup() { for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done; wait || true; }
trap cleanup EXIT
# Only the stock server config: distro drop-ins (AirPlay discovery, device
# quirks) slow start-up past the wait below and reach outside the test.
mkdir -p "$work/pwconf"; cp /usr/share/pipewire/pipewire.conf "$work/pwconf/"
PIPEWIRE_CONFIG_DIR="$work/pwconf" pipewire -c pipewire.conf -P '{ core.name = pipewire-0 }' > "$work/server.log" 2>&1 & pids+=($!)
for i in $(seq 1 100); do if pw-cli info 0 >/dev/null 2>&1; then break; fi; sleep .05; done
"$fixture" > "$work/fixture.log" 2>&1 & pids+=($!)
"$filter" --stream callA --mode off > "$work/A.log" 2>&1 & pids+=($!)
"$filter" --stream callB --mode off > "$work/B.log" 2>&1 & pids+=($!)
find_node() {
    pw-dump | python3 -c 'import json,sys; name=sys.argv[1]; print(next((o["id"] for o in json.load(sys.stdin) if o.get("info",{}).get("props",{}).get("node.name")==name),""))' "$1"
}
for i in $(seq 1 100); do
    a=$(find_node aurora_camera_denoise.callA.camera-effects-fixture)
    b=$(find_node aurora_camera_denoise.callB.camera-effects-fixture)
    if test -n "$a" && test -n "$b"; then break; fi
    sleep .05
done
test -n "$a" && test -n "$b"
# Each output names the device it reads, for per-device capture ownership.
pw-dump > "$work/dump.json"
python3 - "$work/dump.json" <<'PY'
import json, sys
nodes = {o["info"]["props"].get("node.name"): o["info"]["props"] for o in json.load(open(sys.argv[1])) if o.get("type") == "PipeWire:Interface:Node"}
for n in ("aurora_camera_denoise.callA.camera-effects-fixture", "aurora_camera_denoise.callB.camera-effects-fixture"):
    assert nodes[n].get("aurora.camera-denoise.source-path") == "/dev/null", (n, nodes[n].get("aurora.camera-denoise.source-path"))
print("PASS: outputs name their source device")
PY
pw-cli enum-params "$a" Props > "$work/A-off.txt"
pw-cli enum-params "$b" Props > "$work/B-off.txt"
pw-cli set-param "$a" Props '{ params = [ "camera.background" "blur" ] }'
pw-cli enum-params "$a" Props > "$work/A-blur.txt"
pw-cli enum-params "$b" Props > "$work/B-still-off.txt"
# Framing is not supported here; reject the whole mixed transaction.
pw-cli set-param "$a" Props '{ params = [ "camera.background" "replace" "camera.background.path" "/unused.png" "camera.framing" true ] }'
pw-cli enum-params "$a" Props > "$work/A-rejected.txt"
python3 - "$work" <<'PY'
from pathlib import Path
import sys
p=Path(sys.argv[1])
assert 'String "off"' in (p/'A-off.txt').read_text()
assert 'String "off"' in (p/'B-off.txt').read_text()
assert 'String "blur"' in (p/'A-blur.txt').read_text()
assert 'String "off"' in (p/'B-still-off.txt').read_text()
assert 'String "blur"' in (p/'A-rejected.txt').read_text()
assert 'String "replace"' not in (p/'A-rejected.txt').read_text()
print('PASS: effects off, per-stream isolation, control round-trip, unsupported board rejection')
PY

# Verify built-in --ctl PipeWire client helper on named streams.
"$filter" --stream callA --ctl status > "$work/ctl-A-status.txt"
"$filter" --stream callB --ctl status > "$work/ctl-B-status.txt"
grep -q 'framing.supported=false framing=off .*background=blur' "$work/ctl-A-status.txt"
grep -q 'framing.supported=false framing=off .*background=off' "$work/ctl-B-status.txt"
if "$filter" --stream callA --ctl framing=on > "$work/ctl-A-bad.txt" 2>&1; then
    echo "FAIL: --ctl framing=on should fail when framing.supported=false" >&2
    exit 1
fi
"$filter" --stream callA --ctl background=off > "$work/ctl-A-off.txt"
grep -q 'background=off' "$work/ctl-A-off.txt"
"$filter" --stream callA --ctl background=blur > "$work/ctl-A-blur.txt"
grep -q 'background=blur' "$work/ctl-A-blur.txt"
if "$filter" --stream nonexistent --ctl status > "$work/ctl-missing.txt" 2>&1; then
    echo "FAIL: --ctl status on unknown stream should fail" >&2
    exit 1
fi
# Default (unnamed) stream must be targeted when --stream is omitted, without matching callA/callB.
"$filter" --mode off > "$work/default.log" 2>&1 & def_pid=$!; pids+=("$def_pid")
for i in $(seq 1 100); do
    d=$(find_node aurora_camera_denoise.camera-effects-fixture)
    if test -n "$d"; then break; fi
    sleep .05
done
test -n "$d"
"$filter" --ctl status > "$work/ctl-default-status.txt"
test "$(wc -l < "$work/ctl-default-status.txt")" -eq 1
grep -q 'name=aurora_camera_denoise\.camera-effects-fixture .*background=off' "$work/ctl-default-status.txt"
"$filter" --ctl background=blur > "$work/ctl-default-blur.txt"
grep -q 'name=aurora_camera_denoise\.camera-effects-fixture .*background=blur' "$work/ctl-default-blur.txt"
"$filter" --ctl background=off > "$work/ctl-default-off.txt"
grep -q 'name=aurora_camera_denoise\.camera-effects-fixture .*background=off' "$work/ctl-default-off.txt"
kill "$def_pid" 2>/dev/null || true
wait "$def_pid" 2>/dev/null || true
if test -n "$framing_plugin"; then
    # A board with framing: a fixed zoom works without it, and turning framing
    # off alone goes back to the whole picture.
    mkdir -p "$work/backends" "$work/config2/aurora-camera-denoise"
    ln -sf "$(realpath "$framing_plugin")" "$work/backends/libaurora-camera-framing.so"
    printf '[denoise]\nframing-supported = true\nframing-zoom-min = 1.0\nframing-zoom-max = 3.0\nframing-zoom-default = 1.5\n' \
        > "$work/config2/aurora-camera-denoise/denoise.conf"
    XDG_CONFIG_HOME="$work/config2" CDN_BACKEND_DIR="$work/backends" \
        "$filter" --stream callC --mode off > "$work/C.log" 2>&1 & pids+=($!)
    for i in $(seq 1 100); do
        if test -n "$(find_node aurora_camera_denoise.callC.camera-effects-fixture)"; then break; fi
        sleep .05
    done
    expect() {
        "$filter" --stream callC --ctl "$1" > "$work/ctl-C.txt"
        grep -q "$2" "$work/ctl-C.txt" || { echo "FAIL: --ctl $1:" >&2; cat "$work/ctl-C.txt" >&2; exit 1; }
    }
    expect status 'framing.supported=true framing=off zoom=0.000 .*zoom.manual=true'
    expect framing=off,zoom=2.0 'framing=off zoom=2.000'
    expect framing=on 'framing=on zoom=2.000'
    expect framing=off 'framing=off zoom=0.000'
    expect framing=on,zoom=2.0 'framing=on zoom=2.000'
    expect framing=toggle 'framing=off zoom=0.000'
    expect zoom=1.5 'framing=off zoom=1.500'
    expect framing=on,zoom=auto 'framing=on zoom=0.000'
    if "$filter" --stream callA --ctl zoom=2.0 > "$work/ctl-A-zoom.txt" 2>&1; then
        echo "FAIL: --ctl zoom=2.0 should fail without framing support" >&2
        exit 1
    fi
    grep -q 'zoom.manual=false' "$work/ctl-A-status.txt"
    echo "PASS: fixed zoom with and without framing"
fi
echo "PASS: --ctl status, mutation, unsupported-framing rejection, default-stream targeting, and stream isolation"

timeout 12 "$fixture" --sink > "$work/sink.log" 2>&1 & sink=$!;pids+=("$sink")
for i in $(seq 1 100); do if pw-link -i | grep -q effects-test-sink; then break; fi; sleep .05; done
# Link by node: port names differ between PipeWire releases (out_0, capture_1).
pw-link aurora_camera_denoise.callA.camera-effects-fixture effects-test-sink
for i in $(seq 1 100); do if pw-link -i | grep -q aurora_camera_denoise.input; then break; fi; sleep .05; done
pw-link camera-effects-fixture aurora_camera_denoise.input
wait "$sink"
cat "$work/sink.log"
