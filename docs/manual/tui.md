# Terminal UI (usbbridge tui)

A full-screen interface in the terminal, for servers, Raspberry Pis and SSH
sessions where there is no desktop. It controls the local usb-bridge service,
like the desktop app and the command line; quitting it does not stop sharing
or attachments.

```
sudo usbbridge tui          # or without sudo as a member of the usb-bridge group
```

It refreshes every two seconds. If the service is not running, or you lack
access, it says so and keeps retrying.

## Tabs

Switch with `1` to `4`, `tab` / `shift+tab` or the left and right arrows.
Move with the up and down arrows (or `k` / `j`).

**1 Overview**: what this node is, counts of peers, shares, devices in use by
peers and attachments, and the details of each. The "Accepts" line says who
may connect and whether pairing is open; `o` turns
[paired only](security.md#paired-only-listener-on-by-default) on or off.

![Overview](../images/tui-overview.png)

**2 This machine**: the USB devices plugged in here, whether each is shared
and who is using it. `s` (or `enter`) shares the selected device, or stops
sharing it. The MODE column says how a shared device is offered (`USB/IP`
or `serial`). `m` shares a USB serial adapter as a network serial port, or
switches a shared device between a serial port and USB/IP; who may use it
stays as it was.

![This machine](../images/tui-this-machine.png)

**3 Peers**: paired machines and how they are paired. `enter` lists the
devices the selected peer shares with you; in that list `a` attaches one and
`esc` goes back. `u` unpairs the selected peer (it asks first). `v` turns
[reverse connect](reverse-connect.md) to the selected peer on or off; a line
under the peer shows the state of its reverse link.

**4 Attachments**: devices from other machines kept attached here, with
their state and the reason when one is waiting. `d` detaches.

## Pairing

* `c` shows a one-time pairing code for another machine to use.
* `p` opens a form for the address of another machine and the code it
  showed you. `tab` moves to the **Reverse connect** box and `space` ticks
  it, for when this machine has the devices and the other machine cannot
  connect to it.

![Pairing code](../images/tui-pairing-code.png)

## All keys

`?` shows them:

![Help](../images/tui-help.png)
