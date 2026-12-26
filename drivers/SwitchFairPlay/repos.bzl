"""Module extension exposing Apple FairPlay binaries as Bazel repositories (never committed to git).

@fairplay_android holds the ARM64 Android Apple Music libraries fetched by HTTP range request from Apple's CDN.
@fairplay_macos holds the compacted macOS 27 (26A434) FairPlay cache binaries and precomputed Store profile.
"""

load(":android_repo.bzl", "fairplay_android_repository")
load(":macos_repo.bzl", "fairplay_macos_repository")
load(
    ":pins.bzl",
    "ANDROID_APK_URL",
    "ANDROID_LIBS",
    "MACOS_CACHE_FILES",
    "MACOS_PROFILE_GO_SHA256",
    "MACOS_PROFILE_JSON_SHA256",
    "UNICORN_WHEELS",
)

def _fairplay_impl(module_ctx):
    fairplay_android_repository(
        name = "fairplay_android",
        url = ANDROID_APK_URL,
        members = json.encode(ANDROID_LIBS),
    )
    fairplay_macos_repository(
        name = "fairplay_macos",
        cache_pins = json.encode(MACOS_CACHE_FILES),
        profile_go_sha256 = MACOS_PROFILE_GO_SHA256,
        profile_json_sha256 = MACOS_PROFILE_JSON_SHA256,
        unicorn_wheels = json.encode(UNICORN_WHEELS),
    )
    return module_ctx.extension_metadata(reproducible = True)

fairplay = module_extension(
    implementation = _fairplay_impl,
    doc = "Apple FairPlay binaries fetched on demand by SHA-256 pin.",
)
