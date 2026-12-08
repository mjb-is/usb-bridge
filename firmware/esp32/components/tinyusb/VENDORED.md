# TinyUSB, vendored (host part only)

Source: https://github.com/hathach/tinyusb, master at
`e163495` (8 December 2026) with the maintainers' open pull request 4608
(host enumeration: a device that cannot be set up for lack of resources no
longer stops every later enumeration; its port is disabled), merged locally
as `e39bcf5`. The only conflict was a comment in a unit test stub
(`test/unit-test/test/host/usbh/usbh_test_hcd_stubs.c`), which is not
vendored. License: MIT, see `LICENSE`.

The files under `src/` are copies, with the seven patches below on top,
each in `patches/` as made by `git format-patch` (apply in order with
`git am` on `e39bcf5`). `CMakeLists.txt`, `config/tusb_config.h`, this file
and everything outside this folder (`components/ubtusb`: the backend, the
port watchdog, the page's tree) are ours.

## Patches

1. `0001` hub: send the descriptor type in GetHubDescriptor
   (`src/host/hub.c`, `hub.h`). `wValue = HUB_DESC_TYPE_HUB << 8` (0x29,
   USB 2.0 11.24.2.5, as Linux sends). Upstream sends 0, which both VIA
   VL817 hubs (2109:2817) in our setup STALL, and TinyUSB then serves none
   of their ports; WCH 1a86:8091, Genesys 05e3:0610, Super Top 14cd:8601
   and CSR 0a12:4010 accept both. Upstream: pull request 4653 (with a unit
   test commit that is not vendored).
2. `0002` hub: report over-current changes to the application
   (`hub.c`, `hub.h`): weak `tuh_hub_over_current_cb(hub_addr, hub_port,
   active)`, called where the hub driver clears an over-current change
   (port 0 is the hub). Upstream: pull request drafted, on hold (not yet
   seen on real hardware).
3. `0003` host: tell the application why an enumeration was given up
   (`usbh.c`, `usbh.h`): weak `tuh_enum_failed_cb(rhport, hub_addr,
   hub_port, reason)` with `TUH_ENUM_FAIL_NO_ADDRESS` and
   `TUH_ENUM_FAIL_CONFIG_TOO_LONG`, called at the two failure points of
   pull request 4608. Our watchdog marks that port with the reason (shown on
   the page) and never power cycles it. Upstream: pull request 4654
   (follow up to 4608), with 4, 5 and 6.
4. `0004` host: add `tuh_enum_busy(&hub_addr, &hub_port)` (`usbh.c`,
   `usbh.h`): whether an enumeration is in progress and on which port, so
   our watchdog never switches a port off in the middle of its setup, and
   restarts the stack if one setup runs for 30 s.
5. `0005` host: report a given-up enumeration once it has ended (review of
   4654): the callback runs after the attempt is torn down (location saved
   first), and on the root port only for the last retry, so once per
   attachment.
6. `0006` host: `tuh_enum_busy()` is false before the host is started
   (review of 4654).
7. `0007` dwc2: add `hcd_dwc2_usage()`
   (`src/portable/synopsys/dwc2/hcd_dwc2.c`): DWC2 endpoint slots open and
   host channels in use, for the page's pool counters. Upstream: on the
   "possible further pull requests" list.

When 4608 is merged upstream, take master and apply only the patches it
has not taken.

Seen with 4608 on the board (8 December 2026): a Yealink CP700 refused for
a too long configuration descriptor (test build with a 256 byte buffer)
reconnects by itself about 2.3 s after 4608 clears PORT_ENABLE: the VL817
then reports wPortStatus 0x0101, wPortChange 0x0001 (C_PORT_CONNECTION,
still connected, not enabled, no C_PORT_ENABLE), `hub.c` takes that as a
new attach (`STATE_CLEAR_CHANGE`, then `STATE_CHECK_CONN`,
`HCD_EVENT_DEVICE_ATTACH`), and it is set up and refused again, every
2.5 s. So our backend (not TinyUSB) also switches the port's power off
after such a refusal; Retry on the page or a restart switches it on.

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

Files taken: `LICENSE`, `tusb.c`, `tusb.h`, `tusb_option.h`, `common/`,
`osal/`, `host/usbh.c`, `usbh.h`, `usbh_pvt.h`, `hub.c`, `hub.h`, `hcd.h`,
and from `portable/synopsys/dwc2/` `hcd_dwc2.c`, `dwc2_common.c`,
`dwc2_common.h`, `dwc2_type.h`, `dwc2_esp32.h`.

To update: copy the same files from a newer commit, apply the patches above
that upstream has not taken, record its hash here, and test on the board
(the hub stress setup in TESTING.md, hot plug, a forced hub limit and a
forced too long descriptor).
