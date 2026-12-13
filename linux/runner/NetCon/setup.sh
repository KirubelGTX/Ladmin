#!/bin/bash
# setup.sh
# One-shot netcon setup for PC.
# Usage: sudo ./setup.sh <authkey> <peer_hostname>

if [ -z "$1" ]; then
    echo "Usage: sudo $0 <authkey>"
    exit 1
fi

AUTHKEY="$1"
SOCKET="/var/run/tailscale/tailscaled.sock"
STATE="/var/lib/tailscale/tailscaled.state"
TAILSCALED="/data/admin/daemons/tailscaled"
TAILSCALE="/data/admin/daemons/tailscale"

echo "Setting up netcon on PC..."
mkdir -p /data/admin/NetCon
mkdir -p /data/admin/Configuration/NetCon
echo "$AUTHKEY" > /data/admin/NetCon/authkey
chmod 600 /data/admin/NetCon/authkey

if pgrep -f "tailscaled" > /dev/null; then
    echo "tailscaled already running."
else
    echo "Starting tailscaled..."
    sudo "$TAILSCALED" --state="$STATE" --socket="$SOCKET" > /data/admin/NetCon/tailscaled.log 2>&1 &
    sleep 2
fi

echo "Authenticating..."
sudo "$TAILSCALE" --socket="$SOCKET" up --accept-dns=false --hostname="netcon-pc" --authkey="file:/data/admin/NetCon/authkey" || true

MY_HOST="netcon-pc"
PEER_HOST="netcon-phone"

cat > /data/admin/Configuration/NetCon/config.txt <<EOF
peerHost=$PEER_HOST
port=7777
name=$MY_HOST
EOF

echo "Config written. Ready."