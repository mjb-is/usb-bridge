# TinyUSB, vendored (host part only)

Source: https://github.com/hathach/tinyusb, commit
`40f7a5c5a8a4df8088fdf422e39dd475701feca7` (master, 8 December 2026).
License: MIT, see `LICENSE`. The files under `src/` are unchanged copies;
only `CMakeLists.txt`, `config/tusb_config.h` and this file are ours.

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

To update: copy the same files from a newer commit, record its hash here,
and test on the board (all three test devices behind the hub at high
speed, restarts, the drive at 480 Mbit/s).
