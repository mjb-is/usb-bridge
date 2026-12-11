# TCP minimum retransmit timeout on Windows

The Linux node shortens TCP's minimum retransmit timeout for its connections to
a peer, so that a frame an ESP32 board drops at the end of a burst is resent
after tens of milliseconds, not 200 ms (see docs/manual/configuration.md, Quick
resends to an ESP32 board). The Windows node does not do this. This note records
what Windows offers. Not tested on a Windows machine; it is from the
documentation of the cmdlets and of Winsock.

What exists:

* There is no socket option for a per connection minimum retransmit timeout.
  The Winsock control code `SIO_TCP_INITIAL_RTO` sets the initial timeout and
  the number of SYN retransmissions for one socket, which is a different thing.
  `SIO_TCP_SET_ACK_FREQUENCY` changes how often the receiver acknowledges, which
  does not help a sender waiting on its own timer.
* The minimum is a property of a TCP setting template, `MinRtoMs` in
  `Set-NetTCPSetting` (documented range 20 to 300 ms, 300 ms by default). A template
  applies to the connections that match a transport filter made with
  `New-NetTransportFilter`, which matches on local and remote address ranges and
  ports. So a per peer setting is possible, but only as system configuration:

  ```
  New-NetTCPSetting -SettingName usbbridge -MinRtoMs 60
  New-NetTransportFilter -SettingName usbbridge -RemoteAddressStart BOARD_IP -RemoteAddressEnd BOARD_IP
  ```

  (run as administrator; the filter is kept across restarts and has to be removed
  with `Remove-NetTransportFilter` and `Remove-NetTCPSetting`).

Why there is no code for it: both steps change persistent, machine wide network
configuration that outlives the node and needs administrator rights, and the
filter matches an address, not one connection, so it would also change every
other program's traffic to that address. That is not a per connection setting,
so the node does not do it. Someone who needs it on Windows can run the two
commands above for their board's address.
