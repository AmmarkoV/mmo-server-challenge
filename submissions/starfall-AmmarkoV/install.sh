#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04.
#   build-essential  gcc 13 , make , the C library headers
#   cmake git        AmmarServer is fetched at a pinned commit and built from source with its own CMake
#   ca-certificates  fetching that commit over https in build.sh
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends build-essential cmake git ca-certificates
