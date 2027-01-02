#!/bin/bash
# SPDX-License-Identifier: MIT
# Isolated PipeWire server, synthetic source, no session/device inspection.
set -euo pipefail
filter=$1
fixture=$2
work=$3
mkdir -p "$work/runtime" "$work/config";chmod 700 "$work/runtime"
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
# Board has no framing block on this host; reject the whole mixed transaction.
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
echo "PASS: --ctl status, mutation, unsupported-framing rejection, default-stream targeting, and stream isolation"

timeout 12 "$fixture" --sink > "$work/sink.log" 2>&1 & sink=$!;pids+=("$sink")
for i in $(seq 1 100); do if pw-link -i | grep -q effects-test-sink; then break; fi; sleep .05; done
# Link by node: port names differ between PipeWire releases (out_0, capture_1).
pw-link aurora_camera_denoise.callA.camera-effects-fixture effects-test-sink
for i in $(seq 1 100); do if pw-link -i | grep -q aurora_camera_denoise.input; then break; fi; sleep .05; done
# libwebrtc checks the role and description even for Stream/Input/Video.
# Inspect the registry while the filter's on-demand input exists.
pw-dump > "$work/streaming.json"
python3 - "$work/streaming.json" <<'PY'
import json, sys

with open(sys.argv[1]) as f:
    nodes = [o["info"]["props"] for o in json.load(f)
             if o.get("type") == "PipeWire:Interface:Node"]

def camera(props):
    return props.get("media.role") == "Camera" and "node.description" in props

inputs = [p for p in nodes if p.get("node.name") == "aurora_camera_denoise.input"]
assert inputs, "capture stream missing"
assert not any(map(camera, inputs)), "capture stream advertised as a camera"
assert any(camera(p) and p.get("node.name") == "aurora_camera_denoise.callA.camera-effects-fixture"
           for p in nodes), "filtered camera missing"
print("PASS: only the output advertises a camera for callA")
PY
pw-link camera-effects-fixture aurora_camera_denoise.input
wait "$sink"
cat "$work/sink.log"
