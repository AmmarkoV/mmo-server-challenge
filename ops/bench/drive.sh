#!/usr/bin/env bash
# The official benchmark, run as root on the load-generator box (c6in.8xlarge).
# Drives the game-server box (c6in.2xlarge) over SSH on the private network:
#   conformance check -> ramp -> 5-minute hold, stepping down 1,000 until one passes.
# The server is restarted fresh for the check, the ramp and every hold (docs/CORE.md -> Scoring).
# Everything it records lands in $W/out and is uploaded to s3://$BUCKET/runs/$RUN/.
#
# env: SERVER_IP REPO_URL SHA BASE_SHA ENTRY BUCKET RUN
set -uo pipefail
W=/root/bench
mkdir -p "$W/out"
cd "$W"
exec > >(tee -a "$W/out/drive.log") 2>&1

log() { echo "[$(date -u +%H:%M:%S)] $*"; }
ev() {  # record a milestone; events.txt goes up right away so the runner can show progress
  echo "$*" >> "$W/out/events.txt"; log "event: $*"
  if command -v aws >/dev/null; then aws s3 cp --only-show-errors "$W/out/events.txt" "s3://$BUCKET/runs/$RUN/events.txt" || true; fi
}
SSH=(ssh -n -i /root/bench_key -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
     -o ConnectTimeout=10 -o ServerAliveInterval=30 "ubuntu@$SERVER_IP")
srv() { "${SSH[@]}" "$@"; }
upload() { aws s3 cp --recursive --only-show-errors "$W/out" "s3://$BUCKET/runs/$RUN/" || log "upload failed"; }
finish() { ev "status=$1"; upload; exit 0; }

SEED=$(( (RANDOM << 15 | RANDOM) % 1000000000 + 1 ))
BOT_SEED=$(( (RANDOM << 15 | RANDOM) + 1 ))
ev "seed=$SEED"
ev "sha=$SHA"
ev "entry=$ENTRY"

# ---- load generator: tools, tide-bot from the base branch, tuning
log "setting up the load generator"
export DEBIAN_FRONTEND=noninteractive HOME=/root
apt-get update -qq && apt-get install -y -qq build-essential git pkg-config >/dev/null
command -v aws >/dev/null || snap install aws-cli --classic >/dev/null
if ! command -v cargo >/dev/null; then
  curl -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal >/dev/null
fi
. /root/.cargo/env
git clone -q "$REPO_URL" "$W/base" && git -C "$W/base" checkout -q --detach "$BASE_SHA"
(cd "$W/base" && cargo build --release -q -p tide-bot) || finish driver_error
BOT="$W/base/target/release/tide-bot"
bash "$W/base/ops/tune-linux.sh" >/dev/null
ulimit -n 1000000

# ---- server: checkout, tuning (the base branch's script, not the entry's), install, build
log "waiting for the server box"
for i in $(seq 1 60); do srv true && break; sleep 5; done
srv true || finish server_unreachable
scp -q -i /root/bench_key -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
  "$W/base/ops/tune-linux.sh" "ubuntu@$SERVER_IP:/tmp/tune-linux.sh"
"${SSH[@]/#-n/-T}" "sudo bash -s" <<SETUP || finish checkout_failed
set -e
id entrant >/dev/null 2>&1 || useradd -m -s /bin/bash entrant
rm -rf /srv/repo
git clone -q "$REPO_URL" /srv/repo
cd /srv/repo
git fetch -q origin "$SHA"
git checkout -q --detach "$SHA"
chown -R entrant: /srv/repo
bash /tmp/tune-linux.sh >/dev/null
SETUP
srv "test -f /srv/repo/$ENTRY/run.sh" || finish missing_scripts
ena() { srv "dev=\$(ip -o route get 1.1.1.1 | sed -n 's/.* dev \([^ ]*\).*/\1/p'); ethtool -S \$dev | grep allowance" > "$W/out/ena_$1.txt" 2>&1; }

log "install.sh (root)"
srv "cd /srv/repo/$ENTRY && sudo DEBIAN_FRONTEND=noninteractive timeout 1800 bash ./install.sh" > "$W/out/install.log" 2>&1
rc=$?; ev "install_rc=$rc"; [ $rc -eq 0 ] || finish install_failed
log "build.sh (normal user, 10 minutes)"
srv "sudo -u entrant -H bash -c 'cd /srv/repo/$ENTRY && timeout 600 bash ./build.sh'" > "$W/out/build.log" 2>&1
rc=$?; ev "build_rc=$rc"; [ $rc -eq 0 ] || finish build_failed
if srv "test -f /srv/repo/$ENTRY/setup.sh"; then
  log "setup.sh (root)"
  srv "cd /srv/repo/$ENTRY && sudo timeout 600 bash ./setup.sh" > "$W/out/setup.log" 2>&1
  rc=$?; ev "setup_rc=$rc"; [ $rc -eq 0 ] || finish setup_failed
fi

# the map the bots get: the entry's terrain.txt (Tidepool's lives in data/)
TERRAIN=()
if srv "test -f /srv/repo/$ENTRY/terrain.txt"; then
  srv "cat /srv/repo/$ENTRY/terrain.txt" > "$W/terrain.txt"; TERRAIN=(--terrain "$W/terrain.txt")
elif [ "$ENTRY" = entry ]; then
  TERRAIN=(--terrain "$W/base/data/tidepool_terrain.txt")
fi

# ---- one fresh server per stage
start_server() {  # $1 = stage name. A transient systemd unit, so the SSH call returns at once
  srv "sudo systemctl stop 'mmo-*' 2>/dev/null; sudo pkill -KILL -u entrant; sleep 1
       sudo systemd-run --quiet --collect --unit=mmo-$1 --uid=entrant --gid=entrant \
         --working-directory=/srv/repo/$ENTRY --setenv=HOME=/home/entrant \
         --setenv=HOTSPOT_SEED=$SEED --setenv=PORT=7000 -p LimitNOFILE=1000000 \
         -p StandardOutput=file:/tmp/server-$1.log -p StandardError=inherit \
         /bin/bash ./run.sh"
  for i in $(seq 1 30); do
    sleep 1
    srv "ss -uln | grep -q ':7000 '" && return 0
  done
  return 1
}
stop_server() {  # $1 = stage name
  srv "sudo systemctl stop mmo-$1 2>/dev/null; sudo pkill -KILL -u entrant; sudo tail -c 2000000 /tmp/server-$1.log" > "$W/out/server-$1.log" 2>&1
  sleep 3
}
bot() {  # $1 = stage name, rest = tide-bot args; prints the exit code
  "$BOT" --host "$SERVER_IP" --port 7000 --seed "$SEED" --bot-seed "$BOT_SEED" "${TERRAIN[@]}" "${@:2}" > "$W/out/$1.log" 2>&1
  echo $?
}

ena before
# conformance check (as CI runs it)
log "conformance check"
start_server check || { stop_server check; finish no_udp_bind; }
rc=$(bot check --mode check --count 200 --secs 120); stop_server check
ev "check_rc=$rc"
[ "$rc" -eq 0 ] || finish not_conformant

# ramp: one rerun if the load generator stalls (void)
score_of() { python3 -c "import json,sys; print(json.load(open(sys.argv[1]))['score'])" "$1" 2>/dev/null || echo 0; }
for attempt in 1 2; do
  log "ramp (attempt $attempt)"
  start_server ramp || { stop_server ramp; finish no_udp_bind; }
  rc=$(bot ramp --mode ramp --start 1000 --step 1000 --step-secs 60 --window 45 --half 500 --out "$W/out/ramp.json")
  stop_server ramp
  ev "ramp_rc=$rc"
  [ "$rc" -eq 3 ] || break
done
upload
RAMP=$(score_of "$W/out/ramp.json")
ev "ramp_score=$RAMP"
[ "$RAMP" -gt 0 ] || finish done

# 5-minute holds from the ramp's best, stepping down 1,000 until one passes
n=$RAMP
while [ "$n" -gt 0 ]; do
  for attempt in 1 2; do
    log "hold at $n (attempt $attempt)"
    start_server "hold$n" || { stop_server "hold$n"; finish no_udp_bind; }
    rc=$(bot "hold$n" --mode hold --count "$n" --secs 300 --out "$W/out/hold$n.json")
    stop_server "hold$n"
    ev "hold_rc=$n:$rc"
    [ "$rc" -eq 3 ] || break
  done
  upload
  if [ "$(score_of "$W/out/hold$n.json")" -eq "$n" ]; then ev "score=$n"; break; fi
  n=$(( n - 1000 ))
done
ena after
finish done
