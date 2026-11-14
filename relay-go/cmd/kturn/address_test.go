package main

import "testing"

func TestAdvertisedDataAddress(t *testing.T) {
	for _, test := range []struct {
		listen, advertised, expected string
	}{
		{"127.0.0.1:50033", "", "127.0.0.1:50033"},
		{"0.0.0.0:50033", "relay.example.com:60033", "relay.example.com:60033"},
		{"[::]:50033", "[2001:db8::1]:50033", "[2001:db8::1]:50033"},
		{"127.0.0.1:50033", "localhost:050033", "localhost:50033"},
	} {
		actual, err := advertisedDataAddress(test.listen, test.advertised)
		if err != nil || actual != test.expected {
			t.Fatalf("advertisedDataAddress(%q, %q) = %q, %v", test.listen, test.advertised, actual, err)
		}
	}
	for _, address := range []string{
		"0.0.0.0:50033", "[::]:50033", ":50033", "[::ffff:0.0.0.0]:50033", "224.0.0.1:50033",
		"255.255.255.255:50033", "host:0", "host:65536", "host:https", "https://host:50033",
		"host path:50033", "a..b:50033", "-host:50033", "host-:50033", "本机:50033",
	} {
		if _, err := advertisedDataAddress(address, ""); err == nil {
			t.Fatalf("invalid advertised address accepted %q", address)
		}
	}
}
