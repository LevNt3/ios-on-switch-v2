# ModernADI backend

The helper uses the macOS ADI/StoreAMD implementations from `londek/ipadecrypt` v0.9.0. Only the packages used by
`anisette-backend` are vendored. `go.mod` and `go.sum` pin its upstream dependencies, `go.work` keeps this module local,
and `@unicorn` builds Unicorn 2.1.4 (arm64) from source with `unicorn-ios.patch` and `unicorn.BUILD.bazel`.

`MODULE.bazel` imports those dependencies through Gazelle's `go_deps` extension. After changing the vendored Go
packages, regenerate their BUILD files with:

```sh
bazel run //drivers/SwitchFairPlay/modern:gazelle
```

The resulting `//internal/...` labels are repository-root-relative, as emitted by Gazelle. The iOS target and Unicorn
cgo configuration live in `cmd/anisette-backend/BUILD.bazel`; `//drivers/SwitchFairPlay:modern-adi` signs that binary
for the overlay.
