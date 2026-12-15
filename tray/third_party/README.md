# Patched dependencies of the tray icon

## godbus (github.com/godbus/dbus/v5 v5.1.0)

`godbus/` is godbus v5.1.0 (BSD 2-Clause, see `godbus/LICENSE`) without its
tests and examples, run through `gofmt` (comments and build tag lines only,
so CI's format check passes), with one change in `conn.go`: method calls from other
programs are answered one at a time, in the order they came, where upstream
answers each on its own goroutine. `tray/go.mod` points at it with a
`replace` line. Only the Linux tray uses D-Bus.

Why: the menu of a tray icon on Linux is read over D-Bus by the panel. Panels
that use libdbusmenu-gtk (the Raspberry Pi OS panel, XFCE and others) send
several requests at once and expect the answers in order. When they come out
of order the panel loses submenus. On Raspberry Pi OS the submenu of each
device stayed empty ("Children but no menu, someone's been naughty with their
'children-display' property" in `~/.xsession-errors`) until the panel was
restarted. With this change it opens every time, also after the menu has
changed.

Upstream: fyne-io/systray issue 12 traced the same fault to this line; the
libdbusmenu fix was declined (xfce4-panel issue 582, library not maintained)
and godbus kept its behaviour (godbus/dbus issue 327). Still the same in
godbus v5.2.4. Drop this copy if either side changes.

To update: copy the new godbus version here without `*_test.go`,
`_examples`, `CONTRIBUTING.md` and `MAINTAINERS`, run `gofmt -w`, make the same change in
`conn.go`, and change the version in `tray/go.mod`.
