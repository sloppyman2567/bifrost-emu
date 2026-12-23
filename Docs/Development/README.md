# Build and contribute

[All guides](../README.md) · [Install and play instead](../Players/INSTALL.md)

## Work on the code

1. [Build from source](BUILDING.md#building). For a distributable installer, see [AppImage packaging](BUILDING.md#the-installer-appimage).
2. [See how it works and where each part lives](ARCHITECTURE.md), and check [the roadmap](../Project/roadmap.md).
3. [Run the tests](TESTS.md#running-tests), [add a regression case](TESTS.md#adding-a-test) and [prepare a contribution](BUILDING.md#contributing).

## Find a reference

- **Android:** [Asgard commands](Android/ANDROID_APK_REFERENCE.md#the-asgard-command), [APK installation](Android/ANDROID_APK_REFERENCE.md#package-and-runtime-ownership), [runtime overview](Android/ANDROID_RUNTIME.md), [runtime details](Android/ANDROID_RUNTIME_REFERENCE.md), [Binder](Android/ANDROID_BINDER.md), [window plugins](Android/ANDROID_WINDOW_PLUGINS.md).
- **Linux:** [Guest libraries](ROOTFS.md), [Linux linker selection](ROOTFS.md#choose-the-linux-dynamic-linker), [syscall source map](ARCHITECTURE.md#syscall-families), [host integration](HOST_INTEGRATION.md), [embedding Bifrost](EMBEDDING.md).
- **Performance:** [FrostJIT](../../External/frostjit/Docs/JIT.md), [record a profile](PROFILING.md), [window statistics](window-stats.md), [benchmarks](PERFORMANCE.md).
- **Distribution:** [Supported hosts](../Players/SUPPORT.md), [guest trust and security boundaries](../Project/SECURITY.md#guest-trust), [third-party code](../Project/THIRD_PARTY.md).

For previous approaches and older results, see the [archive](../archive/README.md).
