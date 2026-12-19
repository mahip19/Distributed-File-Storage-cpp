#!/usr/bin/env bash
# Stop everything started by run_cluster.sh (and the gateway, if running).
cd "$(dirname "$0")/.."
if [[ -f out/cluster.pids ]]; then
  while read -r pid; do
    [[ -n "$pid" ]] && kill "$pid" 2>/dev/null && echo "  killed $pid" || true
  done < out/cluster.pids
  rm -f out/cluster.pids
fi
pkill -f "out/gateway" 2>/dev/null || true
echo "Cluster stopped."
