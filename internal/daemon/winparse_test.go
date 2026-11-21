package daemon

import "testing"

func TestParseAttachPort(t *testing.T) {
	for in, want := range map[string]int{
		"1\r\n": 1, "12": 12, "successfully attached to port 3": 3, "Port: 4": 4,
		"": 0, "error: cannot connect": 0, "0": 0,
	} {
		if got := ParseAttachPort(in); got != want {
			t.Errorf("ParseAttachPort(%q) = %d, want %d", in, got, want)
		}
	}
}

const stateSample = `{
  "Devices": [
    {"BusId": "1-2", "ClientIPAddress": null, "Description": "Silicon Labs CP210x USB to UART Bridge (COM3)",
     "InstanceId": "USB\\VID_10C4&PID_EA60\\1c285272eea5ed1185d9eba32981d5c7", "IsForced": false,
     "PersistedGuid": "a1b2c3d4-0000-0000-0000-000000000000", "StubInstanceId": null},
    {"BusId": "1-3", "ClientIPAddress": "127.0.0.1", "Description": "USB Input Device",
     "InstanceId": "USB\\VID_046D&PID_C52B\\5&2B8F3A1&0&3", "IsForced": false, "PersistedGuid": null, "StubInstanceId": null},
    {"BusId": null, "ClientIPAddress": null, "Description": "Persisted, unplugged",
     "InstanceId": "USB\\VID_0403&PID_6001\\A50285BI", "IsForced": false, "PersistedGuid": "x", "StubInstanceId": null},
    {"BusId": "2-1", "ClientIPAddress": null, "Description": "Composite",
     "InstanceId": "USB\\VID_0BDA&PID_8153&MI_00\\6&123&0&0000", "IsForced": false, "PersistedGuid": null, "StubInstanceId": null}
  ]
}`

func TestParseUsbipdState(t *testing.T) {
	devs, err := ParseUsbipdState([]byte(stateSample))
	if err != nil {
		t.Fatal(err)
	}
	if len(devs) != 3 {
		t.Fatalf("want 3 plugged devices, got %d: %+v", len(devs), devs)
	}
	d := devs[0]
	if d.BusID != "1-2" || d.Key != "10c4:ea60:1c285272eea5ed1185d9eba32981d5c7" || d.Driver != "shared" || d.InUse {
		t.Fatalf("dongle parsed as %+v", d)
	}
	if devs[1].Serial != "" || devs[1].Key != "046d:c52b" || !devs[1].InUse {
		t.Fatalf("invented instance path must not be a serial: %+v", devs[1])
	}
	if _, err := ParseUsbipdState([]byte("not json")); err == nil {
		t.Fatal("want error for bad JSON")
	}
	g, err := ParseUsbipdGUIDs([]byte(stateSample))
	if err != nil || len(g) != 1 || g["1-2"] != "a1b2c3d4-0000-0000-0000-000000000000" {
		t.Fatalf("guids %v %v", g, err)
	}
	if !ValidGUID(g["1-2"]) || ValidGUID("x") || ValidGUID("a1b2c3d4-0000-0000-0000-000000000000 --force") {
		t.Fatal("ValidGUID")
	}
}
