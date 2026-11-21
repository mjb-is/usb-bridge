#!/bin/bash
# Report which USB/IP and gadget modules this kernel has.
export PATH=/usr/sbin:/sbin:$PATH
k=$(uname -r)
for m in usbip-core usbip-host vhci-hcd dummy_hcd g_mass_storage g_serial libcomposite; do
  if modinfo "$m" >/dev/null 2>&1; then echo "$m: available"; else echo "$m: MISSING"; fi
done
lsmod | grep -E 'usbip|vhci|dummy' || true
echo "kernel $k"
