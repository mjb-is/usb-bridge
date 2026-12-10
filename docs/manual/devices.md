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
| Keyboards, mice, game controllers | expected to work | noticeable lag | latency sensitive: delay is felt directly. Not yet tested on real hardware |
| Drawing tablets | expected to work on a good LAN | not recommended | the most demanding of these: every pen movement is a timed report, so delay and jitter show as lag. Not yet tested on real hardware |
| USB storage | fine (50 to 100 MB/s between test VMs; expect less on a real gigabit LAN) | slow | one machine at a time; for sharing files a network share is better |
| Webcams, audio interfaces | wired LAN only, and may not work | not recommended | isochronous (timed) transfers do not tolerate delay or jitter. Use a wired network, not Wi-Fi, and expect that some will not work. From an ESP32-P4 board (USB speed Mixed) a full speed USB headset works, with gaps under load (see below) |

## Sharing from an ESP32-S3 board

A device shared from the ESP32-S3 board is limited by the board. Its USB port
is full speed only (12 Mbit/s), whatever the device supports. It has 8 host
channels, which is one simple hub with 2 or 3 small devices. Over Wi-Fi it
moves about 36 to 48 KiB/s in USB/IP mode and about 91 to 103 KiB/s in serial
mode. That suits Zigbee coordinators and serial adapters, and does not
suit storage, webcams, audio, Wi-Fi adapters or USB-C docks. Only the board's
virtual test devices have been used through the S3 so far, no real stick yet.
See [the ESP32 guide](../../firmware/esp32/README.md#what-works-on-the-esp32).
Both boards only share: neither can use a device shared by another machine.

## Sharing from an ESP32-P4 board

The ESP32-P4 board (Waveshare ESP32-P4-WIFI6-DEV-KIT) has a high speed
(480 Mbit/s) USB host and its own hub with three sockets, so you can add hubs
and docks. It uses its own 100 Mbit Ethernet port by default, with Wi-Fi 6 as
the fallback. Under Settings, USB speed, Mixed (the default for new boards)
carries high, full and low speed devices together behind high speed hubs and
USB-C docks; Full and High are fallbacks. Each device's link speed shows on
the page's USB tree. A thumb drive at 480M read at about 2.2 MB/s over USB/IP.
Docks, drives and hubs need their own power: a bus powered dock pulled the
board down. We advise at most 5 hubs
in total, counting the board's own hub and hubs built into devices (some
headsets and docks contain hubs), and at most 8 devices in use at once. The
firmware supports up to 10 hubs and 24 devices plugged in (and up to 14
sessions). A device past a limit is not set up: its port is switched off and
the page shows the reason with a Retry button. The board's
page shows how many hubs are in use and how many devices are plugged in and
in use. A device plugged in but not in use costs almost nothing; with many
hubs and busy devices the USB controller's 16 channels are shared between
more polling, so devices can respond more slowly and setups are less
reliable, and each device in use takes some of the board's internal memory. USB also allows at most 5 hubs in a chain;
deeper chains are listed with a warning. See
[the ESP32 guide](../../firmware/esp32/README.md#esp32-p4-waveshare-esp32-p4-wifi6-dev-kit).

USB audio from the P4 (USB speed Mixed, wired network): a Poly Savi 8200
headset base played and recorded through the board to a Linux machine, both
at once, with under 0.1% of packets missed when the board was otherwise
quiet. Linux keeps only about 18 ms of sound in flight, so a network resend
is heard as a gap (up to 200 ms; `ip route add BOARD_IP/32 dev ETH rto_min
20ms` on the using machine brings that to about 40 ms), and heavy traffic on
other devices on the board (a USB drive being read) makes playback fall
behind and can stop it. The S3, and the P4 at Full or High speed, do not
carry audio. Details and limits:
[USB audio](../../firmware/esp32/README.md#usb-audio-esp32-p4-usb-speed-mixed).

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
* **Two of the same model.** A device without a serial number is known by
  `vid:pid`. When two of the same model are plugged in, each is known by
  its socket instead, `vid:pid@busid` (for example `0a12:0001@1-1.3`), so
  either can be attached on its own. Settings made while only one was there
  stay with that one on an ESP32 board.
* **Link timeout.** On mobile or unreliable links keep the default 120 s or
  raise it, so short outages are a pause rather than an unplug. See
  [Configuration](configuration.md#choosing-the-link-timeout).
