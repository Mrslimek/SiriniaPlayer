#!/usr/bin/env bash
# Throwaway MPD sandbox for destructive playlist/queue tests.
#
#   tests/sandbox-mpd.sh start   # prints "MPD_HOST=127.0.0.1 MPD_PORT=16600 ..." env line
#   tests/sandbox-mpd.sh stop
#
# Fixtures: three generated WAVs (alpha/beta/gamma) in a temp music dir,
# null audio output (never touches the user's real sink), all state in
# a temp dir. The user's real mpd (port 6600) is never touched.
#
# Optional HTTP stream output (Phase C verification): with
# MPD_SANDBOX_HTTPD=1 an `httpd` output (flac encoder) is added on
# MPD_SANDBOX_HTTPD_PORT (default 18000, loopback only), so the gated
# test can enable it, play a track, and fetch stream bytes from
# http://127.0.0.1:<port>/mpd.flac.
set -euo pipefail

SANDBOX_DIR="${MPD_SANDBOX_DIR:-/tmp/opencode/mpd-sandbox}"
PORT="${MPD_SANDBOX_PORT:-16600}"

start() {
  mkdir -p "$SANDBOX_DIR/music" "$SANDBOX_DIR/playlists"
  python3 - "$SANDBOX_DIR/music" <<'PY'
import math, struct, sys, wave
from pathlib import Path

out = Path(sys.argv[1])
for name, freq in [("alpha.wav", 440.0), ("beta.wav", 554.0), ("gamma.wav", 659.0)]:
    path = out / name
    if path.exists():
        continue
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(8000)
        frames = b"".join(
            struct.pack("<h", int(12000 * math.sin(2 * math.pi * freq * i / 8000)))
            for i in range(8000)
        )
        w.writeframes(frames)
PY
  cat > "$SANDBOX_DIR/mpd.conf" <<EOF
music_directory "$SANDBOX_DIR/music"
playlist_directory "$SANDBOX_DIR/playlists"
db_file "$SANDBOX_DIR/mpd.db"
state_file "$SANDBOX_DIR/state"
sticker_file "$SANDBOX_DIR/sticker.sql"
log_file "$SANDBOX_DIR/mpd.log"
pid_file "$SANDBOX_DIR/mpd.pid"
bind_to_address "127.0.0.1"
port "$PORT"
audio_output {
    type "null"
    name "sandbox-null"
}
EOF
  if [ "${MPD_SANDBOX_HTTPD:-}" = "1" ]; then
    cat >> "$SANDBOX_DIR/mpd.conf" <<EOF
audio_output {
    type "httpd"
    name "sandbox-stream"
    encoder "flac"
    port "${MPD_SANDBOX_HTTPD_PORT:-18000}"
    bind_to_address "127.0.0.1"
    format "44100:16:2"
    max_clients "8"
    tags "yes"
}
EOF
  fi
  rm -f "$SANDBOX_DIR/mpd.db"
  setsid nohup mpd --no-daemon "$SANDBOX_DIR/mpd.conf" > "$SANDBOX_DIR/mpd.stdout.log" 2>&1 < /dev/null &
  echo $! > "$SANDBOX_DIR/mpd.pid"
  # Wait until the server answers (bounded).
  for _ in $(seq 1 50); do
    if (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null; then
      exec 3>&- 3<&-
      break
    fi
    sleep 0.1
  done
  mpc -h 127.0.0.1 -p "$PORT" update >/dev/null 2>&1 || true
  httpd_env=""
  if [ "${MPD_SANDBOX_HTTPD:-}" = "1" ]; then
    httpd_env=" MPD_SANDBOX_HTTPD_PORT=${MPD_SANDBOX_HTTPD_PORT:-18000}"
  fi
  echo "MPD_HOST=127.0.0.1 MPD_PORT=$PORT MPD_SANDBOX_DIR=$SANDBOX_DIR$httpd_env"
}

stop() {
  if [ -f "$SANDBOX_DIR/mpd.pid" ]; then
    kill "$(cat "$SANDBOX_DIR/mpd.pid")" 2>/dev/null || true
  fi
  rm -rf "$SANDBOX_DIR"
}

case "${1:-}" in
  start) start ;;
  stop) stop ;;
  *) echo "usage: $0 start|stop" >&2; exit 2 ;;
esac
