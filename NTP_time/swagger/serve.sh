#!/usr/bin/env bash
# Serves this folder (index.html + openapi.yaml) for Swagger UI on 127.0.0.1.
# Usage: ./serve.sh [port]   (default port 8099)
set -euo pipefail

PORT="${1:-8099}"
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$DIR"

echo "Swagger UI for NTP_time: open http://127.0.0.1:${PORT}/ in your browser (Ctrl+C to stop)"
exec python3 -m http.server "$PORT" --bind 127.0.0.1
