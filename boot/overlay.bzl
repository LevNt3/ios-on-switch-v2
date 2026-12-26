"""The overlay's Mach-Os //boot:package trusts, each by the source tree/overlay/manifest.json names it by. The release
carries each at overlay/<source> (//release:image_inputs), which @switch_release names overlay/<source>."""

OVERLAY_BINARIES = {
    "//apps/installer:image_ipa": "build/switch-apps/SwitchInstaller.ipa",
    "//drivers/SwitchBluetooth:BlueTool": "build/switch-bluetooth/BlueTool",
    "//drivers/SwitchAudio:SwitchAudioHAL": "build/switch-audio/SwitchAudio.driver/SwitchAudio",
    "//drivers/SwitchJoyCon:joyconpaird": "build/switch-joycon/joyconpaird",
    "//drivers/TegraGM20BMetal:SwitchShaderCompiler": "build/switch-gpu/SwitchShaderCompiler",
    "//drivers/SwitchAppRegistration:switch-appregd": "build/switch-apps/switch-appregd",
    "//drivers/SwitchInstallPolicy:SwitchInstallPolicy": "build/switch-apps/libSwitchInstallPolicy.dylib",
    "//drivers/SwitchLocation:SwitchLocation": "build/switch-location/libSwitchLocation.dylib",
    "//drivers/SwitchAppleID:SwitchActivation": "build/switch-appleid/libSwitchActivation.dylib",
    "//drivers/SwitchAppleID:SwitchAppleID": "build/switch-appleid/libSwitchAppleID.dylib",
    "//drivers/SwitchFairPlay:SwitchBionicShim": "build/switch-fairplay/libSwitchBionicShim.dylib",
    "//drivers/SwitchFairPlay:sapd": "build/switch-fairplay/sapd",
    "//drivers/SwitchFairPlay:modern-adi": "build/switch-fairplay/modern-adi",
    "//drivers/SwitchBootstrap:switch-bootstrap": "build/switch-bootstrap/switch-bootstrap",
    "//drivers/NativeSwitchBlock:switch-sdwake": "build/switch-block/switch-sdwake",
    "//drivers/SwitchVideoDecoders:HEVCH8": "build/switch-video/HEVCH8.videodecoder",
    "//drivers/SwitchVideoDecoders:AVD": "build/switch-video/AVD.videodecoder",
    "//drivers/SwitchVideoEncoders:AVE": "build/switch-video/H264H7.videoencoder",
}

# Derived from Apple's Android APK (@fairplay_android) on the user's Mac; never shipped in release archives.
FAIRPLAY_ANDROID_BINARIES = {
    "//drivers/SwitchFairPlay:SwitchCoreFP": "build/switch-fairplay/libSwitchCoreFP.dylib",
    "//drivers/SwitchFairPlay:SwitchStoreServicesCore": "build/switch-fairplay/libSwitchStoreServicesCore.dylib",
}

FAIRPLAY_CACHE = {
    "//drivers/SwitchFairPlay:cache_" + name: "build/switch-fairplay/cache/" + name
    for name in [
        "AppleMediaServices",
        "CoreFP",
        "CoreFP.icxs",
        "FairPlayIOKit",
        "adid",
        "commerce",
        "fairplayd",
        "store-profile.json",
    ]
}

BOOTSTRAP_PACKAGES = {
    package: "build/switch-bootstrap/packages/" + package + ".deb"
    for package in ["sileo", "ellekit", "uikittools", "launchctl"]
}

BOOTSTRAP_DEVELOPMENT_PACKAGES = {
    "//bootstrap:development_" + package.replace("-", "_"): "build/switch-bootstrap/packages/" + package + ".deb"
    for package in ["openssh-client", "openssh-sftp-server", "openssh-server", "switch-ssh", "top"]
}
