#!/bin/sh
set -e

PORT=8080 /app/inventory &
exec caddy run --config /etc/caddy/Caddyfile --adapter caddyfile