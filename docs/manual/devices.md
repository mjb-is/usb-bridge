# Devices and links

usb-bridge carries real USB traffic, so how well a device works remotely
depends on how much data it moves and how sensitive it is to delay.

| Device | LAN | VPN / internet / 4G | Notes |
|---|---|---|---|
| Zigbee, Thread, Z-Wave, Bluetooth dongles | excellent | good | tiny traffic. Tested over 4G: about 50 ms per request, survives minute-long outages with the default link timeout |
| Serial adapters (FTDI, CP210x, CH340) | excellent | good | as above |
| Licence dongles, security keys | excellent | usually fine | some software checks timing |
| Printers | excellent | fine | large jobs take longer over slow links |
| Scanners | good | slow | a page is many megabytes |
| Keyboards, mice, game controllers | good | noticeable lag | latency is felt directly |
| USB storage | fine (50 to 100 MB/s between test VMs; expect less on a real gigabit LAN) | slow | one machine at a time; for sharing files a network share is better |
| Webcams, audio interfaces | LAN only, at best | not recommended | isochronous (timed) transfers do not tolerate delay or jitter |

## Things to know

* **One user at a time.** A shared device is used by one node at a time
  (the sharing machine loses it too while shared). A second node asking for
  it is told it is in use and waits.
* **Unplugging.** If the device is unplugged on the sharing machine, the
  attachment shows `waiting` and comes back when it is plugged in again.
* **Same driver needed.** The machine using the device needs the driver the
  device would need if plugged in directly (for example the CP210x driver on
  Windows for Sonoff Zigbee dongles).
* **Hubs** cannot be shared, only devices.
* **Link timeout.** On mobile or unreliable links keep the default 120 s or
  raise it, so short outages are a pause rather than an unplug. See
  [Configuration](configuration.md#choosing-the-link-timeout).
