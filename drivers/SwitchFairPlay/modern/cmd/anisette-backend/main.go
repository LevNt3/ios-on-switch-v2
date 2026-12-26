package main

import (
	"bufio"
	"context"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"os"
	"strconv"
	"time"

	"github.com/londek/ipadecrypt/internal/sap/assets"
	"github.com/londek/ipadecrypt/internal/storeauth"
)

var switchHardwareID = []byte{0x02, 0x48, 0x4b, 0x49, 0x4f, 0x53}

type workerRequest struct {
	Op           string `json:"op"`
	Data         string `json:"data,omitempty"`
	Reset        bool   `json:"reset,omitempty"`
	StatePath    string `json:"state_path,omitempty"`
	Session      uint32 `json:"session,omitempty"`
	SettingInfo  string `json:"setting_info,omitempty"`
	TransportKey string `json:"transport_key,omitempty"`
	KeyBag       string `json:"keybag,omitempty"`
}

type workerResponse struct {
	OK        bool              `json:"ok"`
	Error     string            `json:"error,omitempty"`
	Headers   map[string]string `json:"headers,omitempty"`
	Data      string            `json:"data,omitempty"`
	Signature string            `json:"signature,omitempty"`
	State     int32             `json:"state,omitempty"`
	Session   uint32            `json:"session,omitempty"`
}

type worker struct {
	bundle *assets.Bundle
	store  *storeSession
	sap    *sapSession
}

func (w *worker) loadBundle(ctx context.Context) (assets.Bundle, error) {
	if w.bundle != nil {
		return *w.bundle, nil
	}
	bundle, err := assets.Load(ctx)
	if err != nil {
		return assets.Bundle{}, err
	}
	w.bundle = &bundle
	return bundle, nil
}

func (w *worker) close() {
	if w.store != nil {
		w.store.close()
	}
	if w.sap != nil {
		w.sap.close()
	}
}

func (w *worker) handle(ctx context.Context, req workerRequest) workerResponse {
	switch req.Op {
	case "store":
		bundle, err := w.loadBundle(ctx)
		if err != nil {
			return workerResponse{Error: err.Error()}
		}
		headers, _, err := w.store.headers(ctx, bundle)
		if err != nil {
			return workerResponse{Error: err.Error()}
		}
		return workerResponse{OK: true, Headers: headers}

	case "store_provision_start":
		bundle, err := w.loadBundle(ctx)
		if err != nil {
			return workerResponse{Error: err.Error()}
		}
		spim, err := base64.StdEncoding.DecodeString(req.Data)
		if err != nil {
			return workerResponse{Error: fmt.Sprintf("decode store_provision_start data: %v", err)}
		}
		cpim, session, err := w.store.startProvisioning(ctx, bundle, spim)
		if err != nil {
			return workerResponse{Error: err.Error()}
		}
		return workerResponse{
			OK:      true,
			Data:    base64.StdEncoding.EncodeToString(cpim),
			Session: session,
		}

	case "store_provision_finish":
		settingInfo, err := base64.StdEncoding.DecodeString(req.SettingInfo)
		if err != nil {
			return workerResponse{Error: fmt.Sprintf("decode setting_info: %v", err)}
		}
		transportKey, err := base64.StdEncoding.DecodeString(req.TransportKey)
		if err != nil {
			return workerResponse{Error: fmt.Sprintf("decode transport_key: %v", err)}
		}
		var keyBag []byte
		if req.KeyBag != "" {
			keyBag, err = base64.StdEncoding.DecodeString(req.KeyBag)
			if err != nil {
				return workerResponse{Error: fmt.Sprintf("decode keybag: %v", err)}
			}
		}
		if err := w.store.finishProvisioning(req.Session, settingInfo, transportKey, keyBag, switchHardwareID); err != nil {
			return workerResponse{Error: err.Error()}
		}
		return workerResponse{OK: true}

	case "store_erase":
		if err := w.store.erase(); err != nil {
			return workerResponse{Error: err.Error()}
		}
		return workerResponse{OK: true}

	case "sap_exchange":
		bundle, err := w.loadBundle(ctx)
		if err != nil {
			return workerResponse{Error: err.Error()}
		}
		input, err := base64.StdEncoding.DecodeString(req.Data)
		if err != nil {
			return workerResponse{Error: fmt.Sprintf("decode sap_exchange data: %v", err)}
		}
		output, state, err := w.sap.exchange(ctx, bundle, req.Reset, input)
		if err != nil {
			return workerResponse{Error: err.Error()}
		}
		return workerResponse{
			OK:    true,
			Data:  base64.StdEncoding.EncodeToString(output),
			State: state,
		}

	case "sap_sign":
		input, err := base64.StdEncoding.DecodeString(req.Data)
		if err != nil {
			return workerResponse{Error: fmt.Sprintf("decode sap_sign data: %v", err)}
		}
		signature, err := w.sap.sign(input)
		if err != nil {
			return workerResponse{Error: err.Error()}
		}
		return workerResponse{
			OK:        true,
			Signature: base64.StdEncoding.EncodeToString(signature),
		}

	case "sap_teardown":
		w.sap.teardownContext()
		return workerResponse{OK: true}

	case "grandslam":
		if req.StatePath == "" {
			return workerResponse{Error: "missing grandslam state_path"}
		}
		headers, err := runGrandSlam(ctx, req.StatePath)
		if err != nil {
			return workerResponse{Error: err.Error()}
		}
		return workerResponse{OK: true, Headers: headers}

	default:
		return workerResponse{Error: fmt.Sprintf("unknown op %q", req.Op)}
	}
}

func runGrandSlam(ctx context.Context, statePath string) (map[string]string, error) {
	raw, err := os.ReadFile(statePath)
	if err != nil && !os.IsNotExist(err) {
		return nil, fmt.Errorf("read grandslam state: %w", err)
	}
	client := storeauth.NewHTTPClient(nil)
	generated, updated, err := storeauth.AccountHeaders(ctx, client, raw)
	if err != nil {
		return nil, err
	}
	if err := writeFileAtomic(statePath, updated); err != nil {
		return nil, err
	}
	headers := make(map[string]string, len(generated))
	for key, values := range generated {
		if len(values) != 0 {
			headers[key] = values[0]
		}
	}
	return headers, nil
}

func idleDuration() time.Duration {
	if raw := os.Getenv("SWITCH_MODERN_ADI_IDLE_SECS"); raw != "" {
		if secs, err := strconv.Atoi(raw); err == nil {
			if secs <= 0 {
				return 0
			}
			return time.Duration(secs) * time.Second
		}
	}
	return 120 * time.Second
}

func serve(statePath string) int {
	w := &worker{
		store: newStoreSession(statePath),
		sap:   newSAPSession(switchHardwareID),
	}
	defer w.close()

	lines := make(chan []byte, 1)
	go func() {
		scanner := bufio.NewScanner(os.Stdin)
		scanner.Buffer(make([]byte, 64*1024), 4*1024*1024)
		for scanner.Scan() {
			lines <- append([]byte(nil), scanner.Bytes()...)
		}
		close(lines)
	}()

	encoder := json.NewEncoder(os.Stdout)
	timeout := idleDuration()
	var timer *time.Timer
	var timerCh <-chan time.Time
	if timeout > 0 {
		timer = time.NewTimer(timeout)
		defer timer.Stop()
		timerCh = timer.C
	}

	for {
		select {
		case line, ok := <-lines:
			if !ok {
				return 0
			}
			if timer != nil && !timer.Stop() {
				select {
				case <-timer.C:
				default:
				}
			}
			var req workerRequest
			var resp workerResponse
			if err := json.Unmarshal(line, &req); err != nil {
				resp = workerResponse{Error: fmt.Sprintf("invalid request JSON: %v", err)}
			} else {
				resp = w.handle(context.Background(), req)
			}
			if err := encoder.Encode(resp); err != nil {
				return 1
			}
			if timer != nil {
				timer.Reset(timeout)
			}

		case <-timerCh:
			return 0
		}
	}
}

func main() {
	if len(os.Args) >= 3 && os.Args[1] == "serve" {
		os.Exit(serve(os.Args[2]))
	}
	if len(os.Args) != 4 && len(os.Args) != 3 {
		fmt.Fprintln(os.Stderr, "usage: backend serve <state.json> | backend <store|grandslam> <state.json> [endpoint]")
		os.Exit(2)
	}
	ctx := context.Background()
	var headers map[string]string
	var updated []byte
	var err error
	switch os.Args[1] {
	case "store":
		var bundle assets.Bundle
		bundle, err = assets.Load(ctx)
		if err == nil {
			session := newStoreSession(os.Args[2])
			defer session.close()
			headers, updated, err = session.headers(ctx, bundle)
		}
	case "grandslam":
		var raw []byte
		raw, err = os.ReadFile(os.Args[2])
		if err != nil && os.IsNotExist(err) {
			err = nil
			raw = nil
		}
		if err == nil {
			generated, next, gsErr := storeauth.AccountHeaders(ctx, storeauth.NewHTTPClient(nil), raw)
			err = gsErr
			updated = next
			headers = make(map[string]string, len(generated))
			for key, values := range generated {
				if len(values) != 0 {
					headers[key] = values[0]
				}
			}
		}
	default:
		fmt.Fprintf(os.Stderr, "unknown ADI operation %q\n", os.Args[1])
		os.Exit(2)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	result := map[string]any{"headers": headers, "state": json.RawMessage(updated)}
	if err := json.NewEncoder(os.Stdout).Encode(result); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
