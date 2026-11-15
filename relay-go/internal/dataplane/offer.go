package dataplane

import (
	"encoding/binary"
	"errors"
	"net"
	"strconv"
)

const (
	OfferVersion            = 1
	OfferHeaderSize         = 80
	MaximumOfferAddressSize = 512
)

var (
	ErrInvalidOffer        = errors.New("invalid data-plane offer")
	ErrInvalidOfferAddress = errors.New("invalid data-plane offer address")
)

var offerMagic = [4]byte{'R', 'D', 'O', '2'}

type Offer struct {
	Address         string
	RouteID         [16]byte
	Generation      uint64
	ConversationID  uint32
	Role            EndpointRole
	BindingKey      [32]byte
	ExpiresAtUnix   int64
	MaximumDatagram uint16
	KeyRotation     bool
}

func EncodeOffer(offer Offer) ([]byte, error) {
	if err := validateOffer(offer); err != nil {
		return nil, err
	}
	address := []byte(offer.Address)
	payload := make([]byte, OfferHeaderSize+len(address))
	copy(payload[0:4], offerMagic[:])
	payload[4] = OfferVersion
	payload[5] = byte(offer.Role)
	binary.BigEndian.PutUint16(payload[6:8], uint16(len(address)))
	binary.BigEndian.PutUint16(payload[8:10], offer.MaximumDatagram)
	if offer.KeyRotation {
		binary.BigEndian.PutUint16(payload[10:12], 1)
	}
	binary.BigEndian.PutUint32(payload[12:16], offer.ConversationID)
	binary.BigEndian.PutUint64(payload[16:24], offer.Generation)
	binary.BigEndian.PutUint64(payload[24:32], uint64(offer.ExpiresAtUnix))
	copy(payload[32:48], offer.RouteID[:])
	copy(payload[48:80], offer.BindingKey[:])
	copy(payload[80:], address)
	return payload, nil
}

func DecodeOffer(payload []byte) (Offer, error) {
	if len(payload) < OfferHeaderSize || [4]byte(payload[0:4]) != offerMagic || payload[4] != OfferVersion {
		return Offer{}, ErrInvalidOffer
	}
	addressLength := int(binary.BigEndian.Uint16(payload[6:8]))
	if addressLength == 0 || addressLength > MaximumOfferAddressSize || len(payload) != OfferHeaderSize+addressLength {
		return Offer{}, ErrInvalidOffer
	}
	if payload[10] != 0 || payload[11] > 1 {
		return Offer{}, ErrInvalidOffer
	}

	offer := Offer{
		Address:         string(payload[80:]),
		Generation:      binary.BigEndian.Uint64(payload[16:24]),
		ConversationID:  binary.BigEndian.Uint32(payload[12:16]),
		Role:            EndpointRole(payload[5]),
		ExpiresAtUnix:   int64(binary.BigEndian.Uint64(payload[24:32])),
		MaximumDatagram: binary.BigEndian.Uint16(payload[8:10]),
		KeyRotation:     payload[11] == 1,
	}
	copy(offer.RouteID[:], payload[32:48])
	copy(offer.BindingKey[:], payload[48:80])
	if err := validateOffer(offer); err != nil {
		return Offer{}, err
	}
	return offer, nil
}

func validateOffer(offer Offer) error {
	if offer.Role != ServerEndpointRole && offer.Role != ClientEndpointRole {
		return ErrInvalidOffer
	}
	if offer.RouteID == [16]byte{} || offer.Generation == 0 || offer.ConversationID == 0 ||
		offer.BindingKey == [32]byte{} || offer.ExpiresAtUnix <= 0 ||
		offer.MaximumDatagram == 0 || offer.MaximumDatagram > MaximumDatagramSize {
		return ErrInvalidOffer
	}
	if len(offer.Address) == 0 || len(offer.Address) > MaximumOfferAddressSize {
		return ErrInvalidOfferAddress
	}
	host, portText, err := net.SplitHostPort(offer.Address)
	if err != nil || host == "" {
		return ErrInvalidOfferAddress
	}
	port, err := strconv.ParseUint(portText, 10, 16)
	if err != nil || port == 0 {
		return ErrInvalidOfferAddress
	}
	return nil
}
