//go:build ios

package profile

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
)

const (
	pinnedFrameworkUUID  = "5DFC37A5-4689-3F9D-9655-D4774E1D8D08"
	pinnedPluginUUID     = "B8C07F94-4868-3CD7-A59A-F01E8C24C1B7"
	pinnedMetadataSize   = 4807917
	pinnedMetadataSHA256 = "5e92717743272aa84343bd25f6bab6401155f88ade51b704ec535d3e6b5bd421"
	pinnedPagesSize      = 20893696
	pinnedPagesSHA256    = "4fd8cf193ca6e71d52a2d6e68d9ca76907332ff33dade332351c97efe5f0caed"
	pinnedPluginSize     = 138088
	pinnedPluginSHA256   = "e33fff05a6e6593dd91e33fd103b5d3068b62a787c680df33b859f19b3acc4ea"
)

type externalProfile struct {
	FrameworkUUID string   `json:"framework_uuid"`
	PluginUUID    string   `json:"plugin_uuid"`
	Metadata      artifact `json:"metadata"`
	Pages         artifact `json:"pages"`
	Plugin        artifact `json:"plugin"`
}

func decodeGenerated(ctx context.Context) (Data, error) {
	cacheDir := os.Getenv("SWITCH_MODERN_ADI_CACHE")
	if cacheDir == "" {
		cacheDir = "/usr/share/Switch/fairplay/cache"
	}

	raw, err := os.ReadFile(filepath.Join(cacheDir, "store-profile.json"))
	if err != nil {
		return Data{}, fmt.Errorf("read external Store profile: %w", err)
	}

	var ext externalProfile
	if err := json.Unmarshal(raw, &ext); err != nil {
		return Data{}, fmt.Errorf("decode external Store profile: %w", err)
	}

	if ext.FrameworkUUID != pinnedFrameworkUUID || ext.PluginUUID != pinnedPluginUUID ||
		ext.Metadata.Size != pinnedMetadataSize || ext.Metadata.SHA256 != pinnedMetadataSHA256 ||
		ext.Pages.Size != pinnedPagesSize || ext.Pages.SHA256 != pinnedPagesSHA256 ||
		ext.Plugin.Size != pinnedPluginSize || ext.Plugin.SHA256 != pinnedPluginSHA256 {
		return Data{}, errors.New("external Store profile failed pin verification")
	}

	return decodeArtifacts(ctx, ext.FrameworkUUID, ext.PluginUUID, ext.Metadata, ext.Pages, ext.Plugin)
}
