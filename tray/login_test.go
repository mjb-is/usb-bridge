package main

import (
	"encoding/xml"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
)

func TestTaskXML(t *testing.T) {
	const exe = `C:\Program Files\A & B\usbbridge-tray.exe`
	s := strings.Replace(taskXML(exe), "UTF-16", "UTF-8", 1)
	var task struct {
		Group string `xml:"Principals>Principal>GroupId"`
		Level string `xml:"Principals>Principal>RunLevel"`
		Cmd   string `xml:"Actions>Exec>Command"`
		Limit string `xml:"Settings>ExecutionTimeLimit"`
	}
	if err := xml.Unmarshal([]byte(s), &task); err != nil {
		t.Fatal(err)
	}
	// No time limit: the default would stop the icon after three days.
	if task.Cmd != exe || task.Group != "S-1-5-32-544" || task.Level != "HighestAvailable" || task.Limit != "PT0S" {
		t.Fatalf("%+v", task)
	}
}

func TestDesktopEntry(t *testing.T) {
	if s := desktopEntry("/opt/usb bridge/usbbridge-tray"); !strings.Contains(s, "\nExec=\"/opt/usb bridge/usbbridge-tray\"\n") {
		t.Fatal(s)
	}
	if s := desktopEntry("/a%b$c"); !strings.Contains(s, `Exec="/a%%b\\$c"`) {
		t.Fatal(s)
	}
}

func TestStartAtLoginLinux(t *testing.T) {
	if runtime.GOOS != "linux" {
		t.Skip("changes this computer's tasks on Windows")
	}
	dir := t.TempDir()
	t.Setenv("XDG_CONFIG_HOME", dir)
	f := filepath.Join(dir, "autostart", "usbbridge-tray.desktop")
	for _, c := range []struct {
		cmd  string
		want bool
	}{{"off", false}, {"on", true}, {"off", false}, {"default", true}, {"remove", false}} {
		if err := loginCommand(c.cmd); err != nil {
			t.Fatalf("%s: %v", c.cmd, err)
		}
		if _, err := os.Stat(f); (err == nil) != c.want || startAtLogin() != c.want {
			t.Fatalf("after %s: file %v, startAtLogin %v, want %v", c.cmd, err == nil, startAtLogin(), c.want)
		}
	}
	if err := loginCommand("maybe"); err == nil {
		t.Fatal("accepted maybe")
	}
}
