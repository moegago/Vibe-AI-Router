#!/bin/sh
# Build (if needed) and run the router and web UI. Linux and FreeBSD.
set -e
cd "$(dirname "$0")"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/ai-router --config config.json &
ROUTER=$!
trap 'kill $ROUTER 2>/dev/null' EXIT INT TERM
python3 webui/server.py --config config.json
# If the web UI is switched off, keep the router running.
wait $ROUTER
