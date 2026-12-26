package main

import (
	"bytes"
	"context"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"

	"github.com/londek/ipadecrypt/internal/sap/assets"
	"github.com/londek/ipadecrypt/internal/sap/machine"
)

const storeDSID = ^uint64(0)

type persistedState struct {
	Identifier   []byte `json:"Identifier"`
	Provisioning []byte `json:"Provisioning"`
	RoutingInfo  uint64 `json:"RoutingInfo"`
}

type pendingProvisioning struct {
	identifier []byte
	session    uint32
	adi        *machine.ModernADI
}

type storeSession struct {
	statePath string
	state     persistedState
	adi       *machine.ModernADI
	pending   *pendingProvisioning
}

func newStoreSession(statePath string) *storeSession {
	return &storeSession{statePath: statePath}
}

func (s *storeSession) closePending() {
	if s.pending != nil {
		if s.pending.adi != nil {
			_ = s.pending.adi.Close()
		}
		s.pending = nil
	}
}

func (s *storeSession) loadOrGenerateIdentifier() ([]byte, error) {
	if len(s.state.Identifier) == 16 {
		return append([]byte(nil), s.state.Identifier...), nil
	}
	if encoded, err := os.ReadFile(s.statePath); err == nil {
		var existing persistedState
		if json.Unmarshal(encoded, &existing) == nil && len(existing.Identifier) == 16 {
			return existing.Identifier, nil
		}
	}
	identifier := make([]byte, 16)
	if _, err := rand.Read(identifier); err != nil {
		return nil, fmt.Errorf("generate store ADI identity: %w", err)
	}
	return identifier, nil
}

func (s *storeSession) startProvisioning(ctx context.Context, bundle assets.Bundle, spim []byte) ([]byte, uint32, error) {
	if len(spim) == 0 {
		return nil, 0, errors.New("empty store provisioning challenge")
	}
	s.closePending()

	identifier, err := s.loadOrGenerateIdentifier()
	if err != nil {
		return nil, 0, err
	}
	adi, err := machine.OpenModernADI(ctx, bundle, identifier, nil)
	if err != nil {
		return nil, 0, fmt.Errorf("open store ADI runtime for provisioning: %w", err)
	}
	cpim, session, err := adi.StartProvisioning(storeDSID, spim)
	if err != nil {
		_ = adi.Close()
		return nil, 0, fmt.Errorf("start store ADI provisioning: %w", err)
	}
	s.pending = &pendingProvisioning{
		identifier: identifier,
		session:    session,
		adi:        adi,
	}
	return cpim, session, nil
}

func (s *storeSession) finishProvisioning(session uint32, settingInfo, transportKey, keyBag, hardwareID []byte) error {
	if s.pending == nil || s.pending.adi == nil {
		return errors.New("no active store ADI provisioning session")
	}
	if s.pending.session != session {
		return fmt.Errorf("store ADI provisioning session mismatch (%d != %d)", session, s.pending.session)
	}
	pending := s.pending
	s.pending = nil

	if err := pending.adi.EndProvisioning(session, settingInfo, transportKey); err != nil {
		_ = pending.adi.Close()
		return fmt.Errorf("finish store ADI provisioning: %w", err)
	}
	if len(keyBag) != 0 {
		if err := pending.adi.ImportKeyBag(hardwareID, keyBag); err != nil {
			_ = pending.adi.Close()
			return fmt.Errorf("import store FairPlay keybag: %w", err)
		}
	}
	provState, err := pending.adi.State()
	if err != nil {
		_ = pending.adi.Close()
		return fmt.Errorf("read provisioned store ADI state: %w", err)
	}
	nextState := persistedState{
		Identifier:   pending.identifier,
		Provisioning: provState,
	}
	encoded, err := json.Marshal(nextState)
	if err != nil {
		_ = pending.adi.Close()
		return fmt.Errorf("encode provisioned store ADI state: %w", err)
	}
	if err := writeFileAtomic(s.statePath, encoded); err != nil {
		_ = pending.adi.Close()
		return err
	}
	if s.adi != nil {
		_ = s.adi.Close()
	}
	s.adi = pending.adi
	s.state = nextState
	return nil
}

func (s *storeSession) erase() error {
	s.close()
	s.state = persistedState{}
	if err := os.Remove(s.statePath); err != nil && !os.IsNotExist(err) {
		return fmt.Errorf("remove store ADI state: %w", err)
	}
	return nil
}

func (s *storeSession) ensureOpen(ctx context.Context, bundle assets.Bundle) error {
	if s.adi != nil {
		return nil
	}
	encoded, err := os.ReadFile(s.statePath)
	if err != nil {
		return fmt.Errorf("read store anisette state: %w", err)
	}
	var state persistedState
	if err := json.Unmarshal(encoded, &state); err != nil || len(state.Identifier) != 16 {
		return errors.New("invalid store anisette state")
	}
	if len(state.Provisioning) == 0 {
		return errors.New("store AMD state is not provisioned")
	}
	adi, err := machine.OpenModernADI(ctx, bundle, state.Identifier, state.Provisioning)
	if err != nil {
		return fmt.Errorf("open store ADI runtime: %w", err)
	}
	s.state = state
	s.adi = adi
	return nil
}

func (s *storeSession) headers(ctx context.Context, bundle assets.Bundle) (map[string]string, []byte, error) {
	if err := s.ensureOpen(ctx, bundle); err != nil {
		return nil, nil, err
	}
	mid, otp, err := s.adi.RequestOTP(storeDSID)
	if err != nil {
		s.close()
		return nil, nil, err
	}
	updatedProv, err := s.adi.State()
	if err != nil {
		return nil, nil, fmt.Errorf("read store ADI state: %w", err)
	}
	changed := !bytes.Equal(updatedProv, s.state.Provisioning)
	if changed {
		s.state.Provisioning = updatedProv
	}
	encoded, err := json.Marshal(s.state)
	if err != nil {
		return nil, nil, fmt.Errorf("encode store ADI state: %w", err)
	}
	if changed {
		if err := writeFileAtomic(s.statePath, encoded); err != nil {
			return nil, nil, err
		}
	}
	headers := map[string]string{
		"X-Apple-AMD":   base64.StdEncoding.EncodeToString(otp),
		"X-Apple-AMD-M": base64.StdEncoding.EncodeToString(mid),
	}
	return headers, encoded, nil
}

func (s *storeSession) close() {
	s.closePending()
	if s.adi != nil {
		_ = s.adi.Close()
		s.adi = nil
	}
}

func writeFileAtomic(path string, data []byte) error {
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return fmt.Errorf("create state directory: %w", err)
	}
	tmp, err := os.CreateTemp(dir, ".state-*")
	if err != nil {
		return fmt.Errorf("create temp state file: %w", err)
	}
	tmpPath := tmp.Name()
	defer os.Remove(tmpPath)
	if err := tmp.Chmod(0o600); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("chmod temp state file: %w", err)
	}
	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("write temp state file: %w", err)
	}
	if err := tmp.Close(); err != nil {
		return fmt.Errorf("close temp state file: %w", err)
	}
	if err := os.Rename(tmpPath, path); err != nil {
		return fmt.Errorf("replace state file: %w", err)
	}
	return nil
}
