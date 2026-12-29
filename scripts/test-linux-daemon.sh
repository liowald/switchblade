#!/usr/bin/env bash
# Run after build-linux.sh. Requires OpenBSD netcat (netcat-openbsd on Ubuntu).
# Exercise the pre-main client with a private socket and no display or live config.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${1:-$ROOT/.build/switchblade}"
[[ -x "$BIN" ]] || { echo "Missing Linux executable: $BIN" >&2; exit 1; }
umask 077
tmp="$(mktemp -d /tmp/sb-daemon.XXXXXXXX)"
listener=
control=
cleanup() {
  if [[ -n "$control" ]]; then
    kill "$control" 2>/dev/null || true
    wait "$control" 2>/dev/null || true
  fi
  if [[ -n "$listener" ]]; then
    kill "$listener" 2>/dev/null || true
    wait "$listener" 2>/dev/null || true
  fi
  rm -rf "$tmp"
}
trap cleanup EXIT

start_listener() {
  runtime="$(mktemp -d "$tmp/run.XXXXXX")"
  timeout 20 nc -lU "$runtime/switchblade.sock" < "$tmp/ack" > "$tmp/request" &
  listener=$!
  for ((i=0; i<100; i++)); do
    [[ -S "$runtime/switchblade.sock" ]] && return
    sleep 0.01
  done
  echo "Test listener did not start" >&2
  exit 1
}

run() {
  env -i PATH=/usr/bin:/bin XDG_RUNTIME_DIR="$runtime" HOME="$runtime" SWITCHBLADE_HOME="$runtime" \
    timeout 5 "$BIN" "$@"
}

check_cli() {
  local code="$1" pattern="$2" output rc=0
  shift 2
  output="$(run "$@" 2>&1)" || rc=$?
  if [[ -s "$tmp/request" || "$rc" != "$code" || "$output" != *"$pattern"* ]]; then
    echo "switchblade $*: exit=$rc, daemon=$(cat "$tmp/request"), output=$output" >&2
    exit 1
  fi
}

check_daemon() {
  local expected="$1"
  shift
  run "$@"
  wait "$listener"
  listener=
  if [[ "$(cat "$tmp/request")" != "$expected" ]]; then
    echo "switchblade $*: expected $expected, got $(cat "$tmp/request")" >&2
    exit 1
  fi
}

printf 'ok\n' > "$tmp/ack"
start_listener
check_cli 0 '"ok":true' ai-model get
check_cli 0 '"ok":true' opencode-url get
check_cli 0 '"ok":true' opencode_url get
check_cli 0 '"ok":true' opencode-password
check_cli 0 '"ok":true' opencode_password
check_cli 0 '"ok":true' ctl search quit
check_cli 2 'unknown deep link route' 'switchblade://bogus'
check_cli 2 'unknown deep link route' --background 'Switchblade://bogus'
check_cli 2 'unknown deep link route' 'switchblade-dev://bogus'
check_cli 2 'expected at most one URL' 'switchblade://mode/emoji' 'switchblade://mode/clipboard'
check_cli 2 'usage: switchblade gif' gif
check_cli 2 '' --ocr-worker
check_cli 2 'needs a value' --root
# Force a parser error before GPU initialization or the benchmark itself.
for flag in --bench-json --bench-screens --bench-screens-json; do
  check_cli 2 'unknown flag --invalid' "$flag" --invalid
done

# A valid URL reaches the control socket even when the legacy toggle socket
# is listening. Both sockets are private and neither starts the UI.
printf '{"ok":true}\n' > "$tmp/response"
timeout 5 nc -lU "$runtime/control.sock" < "$tmp/response" > "$tmp/url" &
control=$!
for ((i=0; i<100; i++)); do
  [[ -S "$runtime/control.sock" ]] && break
  sleep 0.01
done
[[ -S "$runtime/control.sock" ]] || { echo "Control listener did not start" >&2; exit 1; }
check_cli 0 '' 'switchblade://mode/emoji'
wait "$control"
control=
grep -Fq '"open_url"' "$tmp/url"
grep -Fq 'switchblade://mode/emoji' "$tmp/url"

# The same listener must still receive a plain summon.
check_daemon toggle
for verb in show hide quit; do
  start_listener
  check_daemon "$verb" "$verb"
done
# A directory named like a command or a daemon verb is still a value.
start_listener
check_daemon ping --root gif --background
start_listener
check_daemon ping --root quit --background
echo "Linux daemon CLI routing passed"
