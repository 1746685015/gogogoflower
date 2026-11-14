package main

import (
	"errors"
	"net"
	"strconv"
	"strings"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
)

// Resolve the advertised endpoint without DNS lookups or changing the listener.
func advertisedDataAddress(listen string, advertised string) (string, error) {
	if advertised == "" {
		advertised = listen
	}
	if len(advertised) > dataplane.MaximumOfferAddressSize {
		return "", errors.New("advertised UDP address is too long")
	}
	host, portText, err := net.SplitHostPort(advertised)
	if err != nil || host == "" {
		return "", errors.New("advertised UDP endpoint requires host:port")
	}
	port, err := strconv.ParseUint(portText, 10, 16)
	if err != nil || port == 0 {
		return "", errors.New("advertised UDP port must be in 1..65535")
	}
	if ip := net.ParseIP(host); ip != nil {
		if ip.IsUnspecified() || ip.IsMulticast() || ip.Equal(net.IPv4bcast) {
			return "", errors.New("wildcard UDP listeners require -data-public-address with a reachable IP or DNS name")
		}
	} else {
		if len(host) > 253 {
			return "", errors.New("advertised UDP hostname is too long")
		}
		for _, label := range strings.Split(strings.TrimSuffix(host, "."), ".") {
			if len(label) == 0 || len(label) > 63 || label[0] == '-' || label[len(label)-1] == '-' {
				return "", errors.New("invalid advertised UDP hostname")
			}
			for _, character := range label {
				if (character < 'a' || character > 'z') && (character < 'A' || character > 'Z') &&
					(character < '0' || character > '9') && character != '-' {
					return "", errors.New("advertised UDP hostname must use ASCII DNS labels")
				}
			}
		}
	}
	return net.JoinHostPort(host, strconv.FormatUint(port, 10)), nil
}
