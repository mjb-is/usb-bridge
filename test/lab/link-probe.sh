#!/bin/bash
# Independent probe of a network path: try a TCP connect to HOST:PORT every
# 2 s for MINUTES and log each outage (start, end, length). Lets link outages
# be told apart from product behaviour during a soak.
#   link-probe.sh HOST PORT MINUTES
host=${1:?host}; port=${2:?port}; minutes=${3:-30}
end=$(( $(date +%s) + minutes * 60 ))
down_since=""
while [ "$(date +%s)" -lt "$end" ]; do
  if timeout 3 bash -c "exec 3<>/dev/tcp/$host/$port" 2>/dev/null; then
    if [ -n "$down_since" ]; then
      echo "$(date +%T) link back after $(( $(date +%s) - down_since )) s"
      down_since=""
    fi
  else
    [ -z "$down_since" ] && { down_since=$(date +%s); echo "$(date +%T) link DOWN"; }
  fi
  sleep 2
done
echo "$(date +%T) probe finished"
