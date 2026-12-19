#!/usr/bin/env bash
# Boot the full local cluster: 2 storage nodes + 3 Raft metadata nodes.
# Logs go to out/logs/*.log ; PIDs tracked in out/cluster.pids.
# Stop everything with scripts/stop_cluster.sh
set -euo pipefail
cd "$(dirname "$0")/.."

CONF="${1:-cluster.conf}"
mkdir -p out/logs
: > out/cluster.pids

start() { # id, kind
  local id="$1" kind="$2"
  "./out/${kind}" "$CONF" "$id" > "out/logs/${kind}_${id}.log" 2>&1 &
  echo $! >> out/cluster.pids
  echo "  started ${kind} id=${id} pid=$!"
}

echo "Starting storage nodes..."
start 1  storage_node
start 2  storage_node
echo "Starting metadata (Raft) nodes..."
start 11 metadata_node
start 12 metadata_node
start 13 metadata_node

echo "Cluster up. Logs in out/logs/. Give Raft ~1s to elect a leader."
