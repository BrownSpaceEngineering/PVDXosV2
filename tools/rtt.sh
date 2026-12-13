#!/usr/bin/env bash
# Capture firmware logs (RTT up-channel 1) and framed JPEGs (channel 2) using
# scripts/rtt_logs.py. Images go to logs/images; runs in the background.
# Usage: tools/rtt.sh start [csv [dir]]|stop|status|tail [n]
#   start csv [dir]  also splits the polarity test's lines (ADCS_POLARITY_TEST=1) into one file per line type,
#                    dir/<timestamp>_mag.csv, _gyr.csv, _magavg.csv, _gyravg.csv, _mtq.csv, _mtqnext.csv
#                    (dir defaults to logs/csv; only the types the firmware prints get a file)
set -u
cd "$(dirname "$0")/.." || exit 1
PIDF=/tmp/pvdxos-rtt.pid
CSVPIDF=/tmp/pvdxos-rtt-csv.pid
OUT=/tmp/pvdxos-rtt.log

running() { [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null; }
csv_running() { [ -f "$CSVPIDF" ] && kill -0 "$(cat "$CSVPIDF")" 2>/dev/null; }
stop_csv() { if csv_running; then kill -- "-$(cat "$CSVPIDF")" 2>/dev/null; fi; rm -f "$CSVPIDF"; }

case "${1:-}" in
start)
  if running; then echo "already capturing (pid $(cat "$PIDF")) -> $OUT"; exit 0; fi
  python3 -c 'import pylink' 2>/dev/null || { echo "missing python module: pip install pylink-square" >&2; exit 1; }
  : > "$OUT"
  nohup python3 -u scripts/rtt_logs.py > "$OUT" 2>&1 &
  echo $! > "$PIDF"
  sleep 2
  if ! running; then
    echo "rtt_logs.py exited early. Output:" >&2
    tail -n 20 "$OUT" >&2
    rm -f "$PIDF"; exit 1
  fi
  echo "capturing RTT channel 1 -> $OUT; channel 2 JPEGs -> logs/images (also writes logs/<timestamp>.log)"
  if [ "${2:-}" = "csv" ]; then
    CSVDIR="${3:-logs/csv}"
    mkdir -p "$CSVDIR" || exit 1
    STAMP=$(date +%Y-%m-%d_%H-%M-%S)
    stop_csv
    # Reads $OUT from its first byte (start just emptied it), so the header lines are kept. Own session, so stop can
    # kill the whole pipeline. Escape codes are removed first, since a warning's color reset lands after its newline.
    setsid bash -c '
      tail -n +1 -F "$1" | sed -u "s/\x1b\[[0-9;]*m//g" \
        | awk -F, -v dir="$2" -v stamp="$3" "/^#?(MAG|GYR|MAGAVG|GYRAVG|MTQ|MTQNEXT),/ { sub(/^#/, \"\"); f = dir \"/\" stamp \"_\" tolower(\$1) \".csv\"; print > f; fflush(f) }"
    ' _ "$OUT" "$CSVDIR" "$STAMP" > /dev/null 2>&1 &
    echo $! > "$CSVPIDF"
    echo "splitting polarity-test lines -> $CSVDIR/${STAMP}_<type>.csv"
  fi
  ;;
stop)
  if running; then kill "$(cat "$PIDF")" 2>/dev/null; fi
  stop_csv
  rm -f "$PIDF"; echo "stopped"
  ;;
status)
  if running; then echo "CAPTURING pid $(cat "$PIDF"), $(wc -c < "$OUT") bytes in $OUT"; else echo "NOT CAPTURING"; fi
  ;;
tail)
  tail -n "${2:-100}" "$OUT" 2>/dev/null || echo "no RTT log yet (run: tools/rtt.sh start)"
  ;;
*)
  echo "usage: $0 start|stop|status|tail [n]"; exit 1 ;;
esac
