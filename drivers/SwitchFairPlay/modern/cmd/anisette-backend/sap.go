package main

import (
	"context"
	"errors"
	"fmt"

	"github.com/londek/ipadecrypt/internal/sap/assets"
	"github.com/londek/ipadecrypt/internal/sap/machine"
)

const sapVersion = uint32(200)

type sapSession struct {
	hardware []byte
	guest    *machine.Machine
	context  uint64
}

func newSAPSession(hardware []byte) *sapSession {
	return &sapSession{hardware: append([]byte(nil), hardware...)}
}

func (s *sapSession) ensureGuest(ctx context.Context, bundle assets.Bundle) error {
	if s.guest != nil {
		return nil
	}
	guest, err := machine.Open(ctx, bundle)
	if err != nil {
		return fmt.Errorf("open macOS CoreFP SAP runtime: %w", err)
	}
	s.guest = guest
	return nil
}

func (s *sapSession) teardownContext() {
	if s.guest != nil && s.context != 0 {
		_ = s.guest.Teardown(s.context)
		s.context = 0
	}
}

func (s *sapSession) exchange(ctx context.Context, bundle assets.Bundle, reset bool, input []byte) ([]byte, int32, error) {
	if err := s.ensureGuest(ctx, bundle); err != nil {
		return nil, 0, err
	}
	if reset || s.context == 0 {
		s.teardownContext()
		sapCtx, err := s.guest.Initialize(s.hardware)
		if err != nil {
			return nil, 0, fmt.Errorf("initialize SAP context: %w", err)
		}
		s.context = sapCtx
	}
	output, state, err := s.guest.Exchange(sapVersion, s.hardware, s.context, input)
	if err != nil {
		s.teardownContext()
		return nil, 0, err
	}
	return output, state, nil
}

func (s *sapSession) sign(input []byte) ([]byte, error) {
	if s.guest == nil || s.context == 0 {
		return nil, errors.New("SAP session is not initialized")
	}
	signature, err := s.guest.Sign(s.context, input)
	if err != nil {
		s.teardownContext()
		return nil, err
	}
	if len(signature) == 0 {
		s.teardownContext()
		return nil, errors.New("SAP signature is empty")
	}
	return signature, nil
}

func (s *sapSession) close() {
	s.teardownContext()
	if s.guest != nil {
		_ = s.guest.Close()
		s.guest = nil
	}
}
