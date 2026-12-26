package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"path/filepath"

	"github.com/londek/ipadecrypt/internal/sap/assets"
	"github.com/londek/ipadecrypt/internal/store/profilegen"
)

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

func run() error {
	cacheOut := flag.String("cache-out", "", "output directory for extracted macOS FairPlay cache files")
	profileGo := flag.String("profile-go", "", "output path for generated Go profile source")
	profileJSON := flag.String("profile-json", "", "output path for generated JSON runtime profile")
	flag.Parse()

	if *cacheOut == "" || *profileGo == "" || *profileJSON == "" {
		return fmt.Errorf("required flags: -cache-out, -profile-go, -profile-json")
	}

	if err := os.Setenv("SWITCH_MODERN_ADI_CACHE", *cacheOut); err != nil {
		return fmt.Errorf("configure cache output directory: %w", err)
	}

	ctx := context.Background()

	if _, err := assets.Load(ctx); err != nil {
		return fmt.Errorf("fetch macOS FairPlay assets: %w", err)
	}

	cache, err := assets.OpenRemoteStoreCache(ctx)
	if err != nil {
		return fmt.Errorf("open remote Store cache: %w", err)
	}
	defer cache.Close()

	result, err := profilegen.Generate(ctx, cache)
	if err != nil {
		return fmt.Errorf("generate Store profile: %w", err)
	}

	workspace, err := os.MkdirTemp("", "switch-fairplay-profile-*")
	if err != nil {
		return fmt.Errorf("create temporary workspace: %w", err)
	}
	defer os.RemoveAll(workspace)

	pluginPath := filepath.Join(workspace, "AMSAccountAuthenticationPlugin")
	if err := cache.ExtractAuthenticationPlugin(pluginPath); err != nil {
		return fmt.Errorf("extract authentication plugin: %w", err)
	}

	plugin, err := os.ReadFile(pluginPath)
	if err != nil {
		return fmt.Errorf("read authentication plugin: %w", err)
	}

	goSource, err := result.GoSource(ctx, plugin)
	if err != nil {
		return fmt.Errorf("encode Go profile: %w", err)
	}

	if err := writeFile(*profileGo, goSource); err != nil {
		return err
	}

	jsonBytes, err := result.JSONBytes(ctx, plugin)
	if err != nil {
		return fmt.Errorf("encode JSON profile: %w", err)
	}

	return writeFile(*profileJSON, jsonBytes)
}

func writeFile(path string, data []byte) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return fmt.Errorf("create output directory for %s: %w", path, err)
	}
	if err := os.WriteFile(path, data, 0o644); err != nil {
		return fmt.Errorf("write %s: %w", path, err)
	}
	return nil
}
