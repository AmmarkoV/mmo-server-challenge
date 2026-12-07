#!/usr/bin/env bash
# Runs the server in the foreground. Receives HOTSPOT_SEED and PORT ( default 7000 ) and serves UDP on
# PORT .. PORT+15. Optional : WORKERS ( fan-out threads , default = CPUs ) , HTTP_PORT ( AmmarServer : the
# browser client , its WebSocket on /ws and the observatory , default PORT+1000 , 0 = off ).
set -euo pipefail
cd "$(dirname "$0")"
export PORT="${PORT:-7000}"
export PORTS=16
exec ./build/starfall
