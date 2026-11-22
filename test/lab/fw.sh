#!/bin/bash
# Lab helper: simulate network conditions with nftables (own table, removed by clear).
#   fw.sh no-inbound PORT        refuse incoming connections to PORT, like a
#                                machine behind NAT or a mobile network
#   fw.sh outage IP SECONDS      drop all traffic to and from IP for SECONDS
#   fw.sh clear                  remove every rule this script added
set -euo pipefail
NFT=/usr/sbin/nft
T=usbbtest
ensure() {
  sudo $NFT add table inet $T
  sudo $NFT add chain inet $T input '{ type filter hook input priority -10; }'
  sudo $NFT add chain inet $T output '{ type filter hook output priority -10; }'
}
case "${1:-}" in
no-inbound)
  ensure
  sudo $NFT add rule inet $T input tcp dport "${2:?port}" ct state new drop
  echo "inbound to port $2 blocked"
  ;;
outage)
  ip=${2:?ip}; secs=${3:?seconds}
  ensure
  sudo $NFT add chain inet $T outage_in
  sudo $NFT add chain inet $T outage_out
  sudo $NFT add rule inet $T input ip saddr "$ip" jump outage_in
  sudo $NFT add rule inet $T output ip daddr "$ip" jump outage_out
  sudo $NFT add rule inet $T outage_in drop
  sudo $NFT add rule inet $T outage_out drop
  echo "outage to $ip for ${secs}s"
  sleep "$secs"
  sudo $NFT flush chain inet $T outage_in
  sudo $NFT flush chain inet $T outage_out
  echo "outage over"
  ;;
clear)
  sudo $NFT delete table inet $T 2>/dev/null || true
  echo "cleared"
  ;;
*) echo "usage: fw.sh no-inbound PORT | outage IP SECONDS | clear" >&2; exit 2 ;;
esac
