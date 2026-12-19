#!/usr/bin/env bash
# One command to see the whole thing: build binaries + web UI, boot the cluster,
# start the gateway, and open the dashboard.
#
#   ./scripts/demo.sh
#
# Then visit http://127.0.0.1:8080  (stop with ./scripts/stop_cluster.sh)
set -euo pipefail
cd "$(dirname "$0")/.."

echo "▸ Building C++ binaries…"
make -s storage_node metadata_node client gateway

echo "▸ Building web UI…"
( cd web && npm install --silent && npm run build --silent )

echo "▸ Booting cluster (2 storage + 3 Raft metadata)…"
./scripts/run_cluster.sh >/dev/null
sleep 2

echo "▸ Starting gateway on http://127.0.0.1:8080 …"
pkill -f "out/gateway" 2>/dev/null || true
./out/gateway 8080 web/dist > out/logs/gateway.log 2>&1 &
echo $! >> out/cluster.pids
sleep 1

echo ""
echo "  ✓ Dashboard ready → http://127.0.0.1:8080"
echo "    (dev mode with hot reload: cd web && npm run dev  → http://127.0.0.1:5173)"
echo "    Stop everything:  ./scripts/stop_cluster.sh"
