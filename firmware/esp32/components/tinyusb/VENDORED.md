# TinyUSB, vendored (host part only)

Source: https://github.com/hathach/tinyusb, commit
`40f7a5c5a8a4df8088fdf422e39dd475701feca7` (master, 8 December 2026).
License: MIT, see `LICENSE`. The files under `src/` are copies, with the
six patches below; `CMakeLists.txt`, `config/tusb_config.h` and this file
are ours.

## Patches

Each one stands alone and can be dropped by undoing just its lines.

1. Enumeration no longer stalls when a device cannot be set up for lack of
   resources (`src/host/usbh.c`). Upstream has two bare `TU_ASSERT`s in
   `process_enumeration()`, at `ENUM_SET_ADDR` (no free device or hub
   address, `CFG_TUH_DEVICE_MAX`, `CFG_TUH_HUB`) and at
   `ENUM_GET_FULL_CONFIG_DESC` (configuration descriptor longer than
   `CFG_TUH_ENUMERATION_BUFSIZE`). They return without ending the
   enumeration, so no later port on any hub is ever set up. Now
   `enum_fail_port()` disables that hub port (so the device answers neither
   at address 0 nor at an address given out again) and the enumeration ends
   as failed, so the next port is served. Upstream issues 2177 and 2212,
   both open, not fixed on master as of `e163495` (8 December 2026). The
   upstream maintainers' open pull request 4608 fixes the same two places
   with the same `if` blocks and log lines; ours adds only the
   `enum_fail_port()` call in each. When 4608 is merged, take it and keep
   just `enum_fail_port()` (port disable, and the callback of patch 2).
2. `tuh_enum_failed_cb(rhport, hub_addr, hub_port, reason)`, a weak
   callback with `TUH_ENUM_FAIL_NO_ADDRESS` and
   `TUH_ENUM_FAIL_CONFIG_TOO_LONG` (`usbh.c`, `usbh.h`), called from
   `enum_fail_port()`. To drop it, remove the call there, the weak
   definition and the declarations; patch 1 keeps working without it.
3. `tuh_hub_over_current_cb(hub_addr, hub_port, active)`, a weak callback
   (`src/host/hub.c`, `hub.h`) called where the hub driver clears an
   over-current change, for the hub (port 0) and for each port. Upstream
   clears the change silently.
4. The hub descriptor request (`config_get_hub_descriptor()` in
   `src/host/hub.c`) carries the descriptor type, `wValue = 0x29 << 8`, as
   USB 2.0 11.24.2.5 asks and Linux sends. Upstream sends `wValue = 0`;
   most hubs answer anyway, but the VIA VL817 hub (2109:2817) in a USB-C
   dock STALLs it, and TinyUSB then serves none of that hub's ports.

5. `tuh_enum_busy(&hub_addr, &hub_port)` (`usbh.c`, `usbh.h`): whether an
   enumeration is in progress and on which port. Our stuck setup
   watchdog uses it so it never switches a port off in the middle of its
   enumeration, and restarts the stack if one enumeration runs for 30 s
   (one enumeration that never ends holds every other one, and the hubs'
   status polls with it). Ours only, not offered upstream.
6. `hcd_dwc2_usage()` (`src/portable/synopsys/dwc2/hcd_dwc2.c`): how many
   DWC2 endpoint slots are open and host channels allocated, for the
   status page's pool counters. Ours only.

Offered upstream: 1 and 2 as a follow-up to pull request 4608, 3 and 4 each
as a pull request of their own.

Ours, in `config/tusb_config.h`: 24 devices and 10 hubs, and
`CFG_TUH_DWC2_ENDPOINT_MAX` 140, room for 24 devices with about 4
endpoints each attached plus the hubs (the DWC2 driver's default 16 open
endpoints ran out with five hubs and seven devices, and the next device
failed at address 0).

Why master and not a release: the DWC2 host driver's split transaction
support for periodic (interrupt) endpoints, which HID devices and the
Bluetooth event endpoint need behind a high speed hub, was merged on 10
November 2026 (pull request 4265), after the last release, 0.21.0.

Why TinyUSB at all: ESP-IDF's USB host runs the DWC2 core in descriptor
(scatter gather) DMA mode, in which the core cannot do split transactions,
so ESP-IDF cannot reach full or low speed devices behind a high speed hub.
TinyUSB drives the core in slave mode and does the splits.

Files taken: `tusb.c`, `tusb.h`, `tusb_option.h`, `common/`, `osal/`,
`host/usbh.c`, `usbh.h`, `usbh_pvt.h`, `hub.c`, `hub.h`, `hcd.h`, and from
`portable/synopsys/dwc2/` `hcd_dwc2.c`, `dwc2_common.c`, `dwc2_common.h`,
`dwc2_type.h`, `dwc2_esp32.h`.

To update: copy the same files from a newer commit, apply the patches above
that upstream has not taken, record its hash here, and test on the board (all three test devices behind the hub at high
speed, restarts, the drive at 480 Mbit/s).
