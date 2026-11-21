#!/bin/bash
# Simulate the WAN link dying: silently drop all packets to and from PEER_IP
# for SECONDS (no RST, like a dead 4G link), then restore. Uses a private nft table.
#   link-drop.sh PEER_IP SECONDS
set -u
ip=${1:?peer ip}; secs=${2:?seconds}
sudo nft add table inet usbbtest
sudo nft add chain inet usbbtest in '{ type filter hook input priority -10 ; }'
sudo nft add chain inet usbbtest out '{ type filter hook output priority -10 ; }'
sudo nft add rule inet usbbtest in ip saddr "$ip" drop
sudo nft add rule inet usbbtest out ip daddr "$ip" drop
echo "dropping $ip for ${secs}s from $(date +%T)"
sleep "$secs"
sudo nft delete table inet usbbtest
echo "restored at $(date +%T)"
