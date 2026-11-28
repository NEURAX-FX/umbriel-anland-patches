#!/usr/bin/env bash
# Usage: tests/smoke.sh /absolute/path/to/probe-bundle
# Start only private processes; no production socket, system service, or VT.
set -euo pipefail
bin=$(realpath "${1:?provide probe bundle}")
run=$(mktemp -d "${TMPDIR:-/tmp}/uax.XXXXXX")
printf 'Logs: %s\n' "$run"
export XDG_RUNTIME_DIR=$run HOME=$run/home XDG_CONFIG_HOME=$run/config XDG_STATE_HOME=$run/state
export XDG_CACHE_HOME=$run/cache ANLAND_SOCKET=$run/anland.sock WLR_BACKENDS=anland
export DBUS_SESSION_BUS_ADDRESS=unix:path=$run/no-bus DBUS_SYSTEM_BUS_ADDRESS=unix:path=$run/no-system-bus
# Explicit backend selection ignores this nonexistent parent. Set it to keep
# Umbriel's session-manager environment export out of an isolated test.
export WAYLAND_DISPLAY=unused-private-parent
unset DISPLAY WAYLAND_SOCKET NOTIFY_SOCKET SYSTEMD_EXEC_PID UMBRIEL_SOCKET UMBRIEL_DINIT_READY_FD
export LD_LIBRARY_PATH="$bin/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_STATE_HOME" "$XDG_CACHE_HOME"
cat > "$run/config.toml" <<'TOML'
[general]
xwayland = false
show_cheatsheet = false
autostart = []
TOML
pids=()
cleanup() {
    local p
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null || :; done
    for p in "${pids[@]}"; do wait "$p" 2>/dev/null || :; done
}
trap cleanup EXIT
"$bin/display_daemon" "$ANLAND_SOCKET" >"$run/daemon.log" 2>&1 & pids+=("$!")
for ((i=0; i<100; i++)); do [[ -S $ANLAND_SOCKET ]] && break; sleep .05; done
[[ -S $ANLAND_SOCKET ]]
"$bin/consumer" "$ANLAND_SOCKET" >"$run/consumer.log" 2>&1 & c=$!; pids+=("$c")
"$bin/umbriel" -c "$run/config.toml" >"$run/umbriel.log" 2>&1 & u=$!; pids+=("$u")
export UMBRIEL_SOCKET="$run/umbriel-wayland-0.sock"
for ((i=0; i<300; i++)); do
    if [[ -S $run/umbriel-wayland-0.sock ]] && "$bin/umbriel" outputs 2>/dev/null | grep -Fq ANLAND-1; then break; fi
    if ! kill -0 "$u" || ! kill -0 "$c"; then break; fi
    sleep .05
done
if ! "$bin/umbriel" outputs >"$run/outputs.log" 2>&1 || ! grep -Fq ANLAND-1 "$run/outputs.log"; then
    tail -40 "$run/umbriel.log" >&2; cat "$run/consumer.log" >&2; exit 1
fi
"$bin/pattern" "$run/wayland-0" >"$run/pattern.log" 2>&1 & p=$!; pids+=("$p")
status=0
wait "$c" || status=1
# The final image acknowledges KEY_B. Keep it mapped until the consumer
# has inspected it, then close only this private compositor's connection.
kill -TERM "$u" 2>/dev/null || :
wait "$u" || status=1
wait "$p" || status=1
pids=("${pids[0]}")
cat "$run/outputs.log" "$run/consumer.log" "$run/pattern.log"
if ((status)); then tail -30 "$run/umbriel.log" >&2; exit 1; fi
printf 'PASS: real client pixels, slot rotation and keyboard round trip\n'
