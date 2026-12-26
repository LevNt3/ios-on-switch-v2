"""Pinned external Apple FairPlay inputs fetched on demand into Bazel's repository cache."""

ANDROID_APK_URL = "https://apps.mzstatic.com/content/android-apple-music-apk/applemusic.apk"

ANDROID_LIBS = {
    "libCoreADI.so": {
        "member": "lib/arm64-v8a/libCoreADI.so",
        "offset": 9076690,
        "stored_size": 1352399,
        "stored_sha256": "3178f4b8d06891bc45235fb75212dbb1a8e7939b2939ebc549b2981dd0abd38e",
        "content_size": 1792592,
        "content_sha256": "9d5b557cf3faf88c34c394ab2cd7fc1a3b4acf3aed51f28cd0bc093858107c22",
    },
    "libCoreFP.so": {
        "member": "lib/arm64-v8a/libCoreFP.so",
        "offset": 10429145,
        "stored_size": 6513521,
        "stored_sha256": "912916047e5c10293b6bf2bf069e646297fa9e49f5e21b8c80d138dece2ce9d0",
        "content_size": 8197696,
        "content_sha256": "e35e1b5de1cc796032da6bde5430148b0f0abb38c066059a19bfe0ad1a677b17",
    },
    "libstoreservicescore.so": {
        "member": "lib/arm64-v8a/libstoreservicescore.so",
        "offset": 39182751,
        "stored_size": 932080,
        "stored_sha256": "e67e32cd1b41f6962974863552a9f905a882374e4b7648590714b99fb5eb3839",
        "content_size": 2388480,
        "content_sha256": "bd335e6963ba5ae2f5babca613435ad56d2660a9aee37df35f876c458d105ce4",
    },
}

MACOS_CACHE_FILES = {
    "AppleMediaServices": {
        "size": 14813888,
        "sha256": "95f4558aa2c0ccd9f96ed479e336b630b46bf4b4e0baabc1c1ac8c7d55e21ab4",
    },
    "CoreFP": {
        "size": 30764976,
        "sha256": "afbc123e688a822d980d5816cc2b52f69fde669d1dca92cf85627e1cbee587f6",
    },
    "CoreFP.icxs": {
        "size": 7365344,
        "sha256": "cb8f55330ec567da3e692dab5f5388bed0312dd9093340477c5759078cc2aa7b",
    },
    "FairPlayIOKit": {
        "size": 2132320,
        "sha256": "47452960ec010d3a80b02cceec73a65f8a9758850fd0fb7b2fdac7a5d1b81025",
    },
    "adid": {
        "size": 3047808,
        "sha256": "43419a206c28bc93ecb8884256088d18306a0a462350f83adbced8e60a94e390",
    },
    "commerce": {
        "size": 2735088,
        "sha256": "c4b2088dd39aeb353f59cb57597902e8317aec66ae7da0414b03c5f932771343",
    },
    "fairplayd": {
        "size": 17389744,
        "sha256": "1e58d37e9602dd0ca5e24b14762063b6c310248b4d3a94272771d815e4ea1784",
    },
}

MACOS_PROFILE_GO_SHA256 = "0a77c1b8c42f4157befac81779f2233d308b3d67d057d7785f8398021f38d9fc"
MACOS_PROFILE_JSON_SHA256 = "884bc34bc55a049b2e7fed42fa034f505cacc847bb8c51b371986ce1999b2cb3"

UNICORN_WHEELS = {
    "darwin/amd64": {
        "version": "2.1.4",
        "url": "https://files.pythonhosted.org/packages/c8/a7/92b47771e2107a201632a199cec91e8a81ee8a071ca6b7e7d600d8c61ac9/unicorn-2.1.4-cp37-abi3-macosx_10_9_x86_64.whl",
        "archive_sha256": "2a6f738fab5fabffa56af1e7bbf16ea1e91466c342f8dc64f125bd70f36c6b80",
        "library_sha256": "51c4a6f3ce22628ecd3acd1c49b921a818ffb989ca2c473134cc7eb06094f256",
        "member": "unicorn/lib/libunicorn.2.dylib",
        "filename": "libunicorn.2.dylib",
    },
    "darwin/arm64": {
        "version": "2.1.4",
        "url": "https://files.pythonhosted.org/packages/6c/ae/4943c6f8524d729ec7d5e69df6407ea05d710fe77471d91cecf3fc64eb57/unicorn-2.1.4-cp37-abi3-macosx_11_0_arm64.whl",
        "archive_sha256": "d6c93e0f60328d8f4a1792af3f834137a28050fcc2305f2ec01efe8558a9844e",
        "library_sha256": "7207c8e3d7a63118fb0bca73e01816797fd51b1d8a39a4cbc7abfd562ee59c85",
        "member": "unicorn/lib/libunicorn.2.dylib",
        "filename": "libunicorn.2.dylib",
    },
    "linux/amd64": {
        "version": "2.1.4",
        "url": "https://files.pythonhosted.org/packages/e7/df/ded5e3684c2d7600b30cc8a7530277b8cb36644a1a9d34cade7ebb45604c/unicorn-2.1.4-cp37-abi3-manylinux_2_17_x86_64.manylinux2014_x86_64.whl",
        "archive_sha256": "9d6e6dea140560de4ebd8446661f7ef84a357d428c14a3ef09dacd306ec8c239",
        "library_sha256": "ddb196ec82b52e502c18e4a34478bf7b9f61c83c2ebaa95c74d8ded45a95da9c",
        "member": "unicorn/lib/libunicorn.so.2",
        "filename": "libunicorn.so.2",
    },
    "linux/arm64": {
        "version": "2.1.4",
        "url": "https://files.pythonhosted.org/packages/33/9f/32d41eb942221bcf4417cdc65537fc8b3bbbd6079d6c161e621f1dd4e94a/unicorn-2.1.4-cp37-abi3-manylinux_2_17_aarch64.manylinux2014_aarch64.whl",
        "archive_sha256": "bd1fb0c9af5f57e356d8a96928b4fe045b2e18f308ef23b481d5f970008aa722",
        "library_sha256": "a0b99458a82e268aee258205a40590411c3a9f28e42abf2942ce4e87b7d9ac65",
        "member": "unicorn/lib/libunicorn.so.2",
        "filename": "libunicorn.so.2",
    },
}
