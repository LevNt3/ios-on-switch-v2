//go:build !ios

package profile

import "context"

func decodeGenerated(ctx context.Context) (Data, error) {
	return decodeArtifacts(ctx, generatedFrameworkUUID, generatedPluginUUID, generatedMetadata, generatedPages, generatedPlugin)
}
