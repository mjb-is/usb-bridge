#!/bin/bash
# Drive the real TUI against the lab node inside tmux, capture screens and
# check outcomes: share and unshare a device, open the pairing code and help.
set -u
command -v tmux >/dev/null || sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq tmux >/dev/null 2>&1
~/src/test/lab/ub.sh install || { echo "TUI SMOKE FAIL: build"; exit 1; }
~/src/test/lab/ub.sh start srv >/dev/null || { echo "TUI SMOKE FAIL: node"; exit 1; }
~/src/test/lab/ub.sh unshare 46f4:0001:UBSTICK0002 >/dev/null 2>&1
tmux kill-session -t ubtui 2>/dev/null
tmux new-session -d -s ubtui -x 130 -y 32 "sudo $HOME/usbbridge-test/usbbridge --dir /var/lib/usbbridge-test tui"
sleep 1
tmux has-session -t ubtui 2>/dev/null || { echo "TUI SMOKE FAIL: TUI did not start"; exit 1; }
fail=0
screen() { tmux capture-pane -p -t ubtui | sed '/^\s*$/d'; }
shot() { sleep 1.5; echo "===== $1"; screen; }
expect() { if screen | grep -Eq "$1"; then echo "  ok: $2"; else echo "  FAIL: $2"; fail=1; fi; }

shot "start (overview)"
expect 'node srv' "header shows the node"
tmux send-keys -t ubtui 2; sleep 0.3
tmux send-keys -t ubtui j; sleep 0.3
tmux send-keys -t ubtui j; sleep 0.3
tmux send-keys -t ubtui s
shot "share UBSTICK0002 (third row) with separate key presses"
expect '^> 2-2 +5G +storage +yes' "2-2 selected and shared"
tmux send-keys -t ubtui s
shot "unshare it again"
expect '^> 2-2 +5G +storage +- ' "2-2 unshared"
tmux send-keys -t ubtui 'kks'
shot "bundled keys kks: move up twice, share 1-4"
expect '^> 1-4 .* yes ' "bundled keys handled, 1-4 shared"
tmux send-keys -t ubtui s
sleep 1.5
tmux send-keys -t ubtui c
shot "pairing code"
expect '[0-9A-Z]{4}-[0-9A-Z]{4}-[0-9A-Z]{4}' "code shown"
tmux send-keys -t ubtui x; sleep 0.3
tmux send-keys -t ubtui 3
shot "tab 3: peers"
expect '3 Peers' "peers tab"
tmux send-keys -t ubtui '?'
shot "help"
expect 'Keys' "help box"
tmux send-keys -t ubtui x; sleep 0.3
tmux send-keys -t ubtui q
sleep 1
if tmux has-session -t ubtui 2>/dev/null; then echo "  FAIL: did not quit"; fail=1; tmux kill-session -t ubtui; else echo "  ok: quit cleanly"; fi
if [ $fail = 0 ]; then echo "TUI SMOKE PASS"; else echo "TUI SMOKE FAIL"; fi
