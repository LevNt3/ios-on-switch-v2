# dsc

Reads a mounted arm64e `dyld_shared_cache` and its subcaches read-only over `mmap`, paired with the symbol tables under
`~/Library/Application Support/switch-ios/symbols/<build>/`. Mounted cryptex DMGs under `/Volumes` are read-only, so
mapping the subcaches directly avoids writing sidecar `.a2s` files onto the volume.

```sh
bazel run //tools/dsc -- find _updateLayoutWithCompletion --image SpringBoard --build 24B119
bazel run //tools/dsc -- class SBiPadOSPlatformSwitcherModifier --image SpringBoard
bazel run //tools/dsc -- dis 0x2277f5bf0 --count 40
bazel run //tools/dsc -- xrefs _updateLayoutWithCompletion: --selector --image SpringBoard
```

`--dsc` defaults to the first mounted `*SystemCryptex*` shared cache under `/Volumes` and infers `--build` from its
volume name. `dis` wraps raw instructions in a small temporary Mach-O object for `llvm-objdump` and annotates branch
targets, shared-cache branch islands, `__objc_stubs` selectors, strings, and classrefs. `class` decodes `class_ro_t`,
ivars with offsets, and iOS 16+/27 small relative method lists. `xrefs` scans an image's `__TEXT.__text` for direct
branches, ObjC stub calls to a selector, and `adrp`+`add`/`ldr` references.
