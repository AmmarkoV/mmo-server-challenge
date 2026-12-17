#!/usr/bin/env bash
# Optional per-entry system settings , applied on top of ops/tune-linux.sh. Big Heist needs nothing extra :
# its sockets ask for 32 MB buffers , which tune-linux.sh's rmem_max / wmem_max already allow.
true
