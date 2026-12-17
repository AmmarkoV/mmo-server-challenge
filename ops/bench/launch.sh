#!/usr/bin/env bash
# Runs on the GitHub runner: starts a fresh server box and load-generator box,
# runs drive.sh on the load generator through SSM, and downloads what it recorded.
# Termination is a separate workflow step (it runs even if this one fails),
# and both boxes power off (= terminate) on their own after 6 hours regardless.
#
# env: RUN ENTRY SHA BASE_SHA REPO_URL OUT
#      BENCH_BUCKET BENCH_SUBNET BENCH_SG BENCH_PG BENCH_PROFILE   (repo variables, from the CloudFormation stack)
set -euo pipefail
: "${RUN:?}" "${ENTRY:?}" "${SHA:?}" "${BASE_SHA:?}" "${REPO_URL:?}" "${OUT:?}"
: "${BENCH_BUCKET:?}" "${BENCH_SUBNET:?}" "${BENCH_SG:?}" "${BENCH_PG:?}" "${BENCH_PROFILE:?}"
HERE="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$OUT"
KEYDIR=$(mktemp -d)   # never inside $OUT (that gets uploaded as an artifact)
ssh-keygen -t ed25519 -N '' -q -f "$KEYDIR/key" -C "bench-$RUN"

AMI=$(aws ssm get-parameter --query Parameter.Value --output text \
  --name /aws/service/canonical/ubuntu/server/24.04/stable/current/amd64/hvm/ebs-gp3/ami-id)

cat > "$KEYDIR/server-ud.sh" <<UD
#!/bin/bash
echo "$(cat "$KEYDIR/key.pub")" >> /home/ubuntu/.ssh/authorized_keys
shutdown -P +360
UD
cat > "$KEYDIR/loadgen-ud.sh" <<UD
#!/bin/bash
cat > /root/bench_key <<'KEY'
$(cat "$KEYDIR/key")
KEY
chmod 600 /root/bench_key
shutdown -P +360
UD

launch() {  # $1 role, $2 type, $3 user-data file, rest = extra args
  aws ec2 run-instances --image-id "$AMI" --instance-type "$2" --count 1 \
    --subnet-id "$BENCH_SUBNET" --security-group-ids "$BENCH_SG" --placement "GroupName=$BENCH_PG" \
    --instance-initiated-shutdown-behavior terminate \
    --metadata-options HttpTokens=required,HttpEndpoint=enabled \
    --block-device-mappings '[{"DeviceName":"/dev/sda1","Ebs":{"VolumeSize":40,"VolumeType":"gp3","DeleteOnTermination":true}}]' \
    --user-data "file://$3" \
    --tag-specifications "ResourceType=instance,Tags=[{Key=Name,Value=mmo-bench-$1-$RUN},{Key=mmo-bench,Value=$RUN}]" \
    "${@:4}" --query 'Instances[0].InstanceId' --output text
}
echo "launching boxes ($AMI)"
SRV=$(launch server c6in.2xlarge "$KEYDIR/server-ud.sh")
LG=$(launch loadgen c6in.8xlarge "$KEYDIR/loadgen-ud.sh" --iam-instance-profile "Name=$BENCH_PROFILE")
echo "server $SRV, load generator $LG"
aws ec2 wait instance-running --instance-ids "$SRV" "$LG"
SERVER_IP=$(aws ec2 describe-instances --instance-ids "$SRV" --query 'Reservations[0].Instances[0].PrivateIpAddress' --output text)

# user data has run by the time status checks pass; then the server box loses its
# metadata service (it has no IAM role anyway; this just leaves nothing to read)
aws ec2 wait instance-status-ok --instance-ids "$SRV" "$LG"
aws ec2 modify-instance-metadata-options --instance-id "$SRV" --http-endpoint disabled >/dev/null

echo "waiting for SSM on the load generator"
for i in $(seq 1 60); do
  s=$(aws ssm describe-instance-information --filters "Key=InstanceIds,Values=$LG" \
      --query 'InstanceInformationList[0].PingStatus' --output text 2>/dev/null || true)
  [ "$s" = Online ] && break
  sleep 10
done

python3 - "$HERE/drive.sh" "$KEYDIR/params.json" <<PY
import base64, json, sys
b64 = base64.b64encode(open(sys.argv[1], 'rb').read()).decode()
env = dict(SERVER_IP="$SERVER_IP", REPO_URL="$REPO_URL", SHA="$SHA", BASE_SHA="$BASE_SHA",
           ENTRY="$ENTRY", BUCKET="$BENCH_BUCKET", RUN="$RUN")
exports = " ".join(f"{k}='{v}'" for k, v in env.items())
json.dump({"commands": [f"echo {b64} | base64 -d > /root/drive.sh", f"env {exports} bash /root/drive.sh"],
           "executionTimeout": ["19800"]}, open(sys.argv[2], "w"))
PY
CMD=$(aws ssm send-command --instance-ids "$LG" --document-name AWS-RunShellScript \
  --parameters "file://$KEYDIR/params.json" --timeout-seconds 600 \
  --output-s3-bucket-name "$BENCH_BUCKET" --output-s3-key-prefix "runs/$RUN/ssm" \
  --query Command.CommandId --output text)
echo "benchmark started (SSM command $CMD); this takes 30-120 minutes"

while :; do
  sleep 60
  st=$(aws ssm get-command-invocation --command-id "$CMD" --instance-id "$LG" --query Status --output text 2>/dev/null || echo Pending)
  case "$st" in Pending|InProgress|Delayed) ;; *) break ;; esac
  aws s3 cp --quiet "s3://$BENCH_BUCKET/runs/$RUN/events.txt" - 2>/dev/null | tail -n 1 || true
done
echo "driver finished: $st"
aws s3 cp --recursive --only-show-errors "s3://$BENCH_BUCKET/runs/$RUN/" "$OUT/" || true
rm -rf "$KEYDIR"
