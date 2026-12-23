# zlib's inflate, as Android builds it

Files of [platform/external/zlib](https://android.googlesource.com/platform/external/zlib/) (Android's copy of Chromium's zlib,
1.3.0.1) at commit `86ee64e75fa5f8bce2c8c356138035642429cd05`, branch `android15-qpr2-release`. They are unchanged except
`inffast.h`, which Bifrost altered (it says how). The license is in `LICENSE` and at the top of `zlib.h`.

`Source/System/Core/Inflate/` compiles them into the emulator under zlib's own `z_` prefix, so that the host's libz keeps its names.
They must stay Android's version: the native code works on the stream state that the app's `libz.so` allocated, so
`struct inflate_state` has to have the same layout.
