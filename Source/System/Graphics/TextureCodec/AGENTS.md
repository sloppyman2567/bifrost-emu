# Texture codec

Codecs that let a guest use texture formats the host GPU lacks. Today: ASTC LDR (2D) to BC7 for
Vulkan and to RGBA8 for OpenGL ES, and ETC1/ETC2 to RGBA8 for OpenGL ES and Vulkan (EAC R11 and RG11 to RG16 for Vulkan), each on the CPU and as GPU compute shaders. No Vulkan, GL or guest-memory
types here; the thunks call these and run the shaders.

## Ownership

- `AstcDecode.*`: an ASTC LDR block or image to RGBA8, from the Khronos Data Format Specification's ASTC chapter, and its shader as
  OpenGL ES 3.1 source (`astc_compute_source`).
- `Bc7Encode.*`: RGBA8 4x4 block to BC7; `Bc7Tables.hpp` holds the partition and anchor tables.
- `AstcToBc7.*`: a whole image region, decoded and encoded in strips across threads.
- `EtcDecode.*`: an ETC1/ETC2/EAC image to RGBA8 or RG16, and its shader as OpenGL ES 3.1 source (`etc_compute_source`).
- `Shaders/`: the GPU versions, `astc_decode.comp` (one texel per invocation, to RGBA8), `bc7_mode6.comp` (one block per
  invocation) and `etc_decode.comp` (one texel per invocation). The two decoders are also OpenGL ES's: the generated header keeps their text, so they stay within
  what GLSL 450 and ESSL 310 share (no implicit int and uint mixing). `Tools/CodeGen/spirvgen.py` compiles them into `Include/Generated/TextureCodecSpirv.hpp` with each source's
  SHA-256; `make spirvgen` regenerates (needs `glslc` and `spirv-val`), `make spirvgen-check` (in `generated-check`)
  compares the hashes and needs neither.

## Local Contracts

- The decoder follows the specification, not another decoder's quirks: sRGB mode expands endpoints with `0x80`,
  results are the top 8 bits of the UNORM16 interpolation, HDR endpoint modes, HDR void extents and every illegal
  encoding give opaque magenta and a `false` return. It is LDR and 2D only; 3D and HDR formats are not offered.
- `Bc7Tables.hpp` is generated from the BPTC chapter's tables and not edited by hand. The specification's bold mark
  for two-subset partition 35 disagrees with its anchor table (pixel 2 against 8); the anchor table is right: a real
  GPU (RADV) decoded blocks of every mode and all 64 partitions, partition 35 included, exactly as an independent
  decoder does.
- `etc_decode.comp` and the C++ decoder in `EtcDecode.cpp` must give the same texels: change them together, tables included. The shader is
  compiled for Vulkan and by the OpenGL ES driver (`GL_ES`), so it keeps to what GLSL 450 and ESSL 310 share.
- The encoder produces modes 0, 1, 2, 3, 6 and 7 from one mode table and one fitter. An opaque block never gains
  transparency (mode 6 forces its p-bits). A flat colour is within one level per channel, not exact: a p-bit is shared
  by all channels of an endpoint. `Bc7Options::accept_error` trades speed for quality; the defaults were chosen from a
  sweep on game screenshots (46 to 52 dB against the source; 7.75 Mpix/s per thread over six screenshots on a 5800X3D).
- The SSE2 index search (`assign_indices_n`, four palette distances per `PMADDWD`), the integer partition moments and the
  partition bound in `rank_partitions` (a partition is skipped only when trace minus the Frobenius norm already reaches the
  last kept score) are exact: output was byte-identical to the scalar encoder on six game screenshots. Keep any further
  speed change exact, or treat it as a quality change and measure it.
- `transcode_astc_to_bc7` works in strips of lcm(4, block height) rows so temporary memory is a few hundred kilobytes
  per thread, and its helper threads run at nice 19 so they only take idle cycles; it repeats edge texels into partial
  BC7 blocks. `Bc7Cache` keeps finished transcodes under a 128-bit hash of the blocks (four multiply-xorshift lanes) and the
  shape (size, footprint, colour space), least recently used out first, never holding an entry above a quarter of its capacity. All functions
  are reentrant (static tables only).
- `astc_decode.comp` is a port of `AstcDecode.cpp` and must stay bit-exact with it, magenta included: change them together.
  It takes the unquantization tables from `astc_unquantization_tables`, never a copy. `bc7_mode6.comp` follows the encoder's
  mode-6 path (two starts, refits, per-endpoint p-bits, alpha 255 kept) in float, so about 1% of blocks differ from the CPU's
  in their last bits; it is the fast path, with no partitioned modes (cartoon-style images lose up to about 6 dB against the
  CPU's default). A shader that needs more than its push constants and three storage buffers needs the thunk's
  `run_gpu` changed too.

## Work Guidance

- Keep the encoder deterministic: output must not depend on thread count or optimisation level (the host test checks
  both).

## Verification

- `make test-astc-bc7-transcode`: hand-built ASTC blocks, trit/quint and unquantization properties, a fuzz, every BC7
  mode packed and decoded by an independent decoder, and the strip transcoder over all 14 footprints. It is not
  compared with ARM's reference decoder or a GPU's ASTC path, and it does not run the shaders.
- `gles_compressed` compares both ETC2 and both ASTC decoders with the host driver's, on random blocks of every format (large uploads take the shader,
  small ones the CPU). `vulkan_etc2_shader` and `vulkan_etc2_cpu` compare all ten formats, EAC included, with sums from RADV's decoder.
  Its ASTC blocks are a mix of random ones and ones with a legal weight grid, so partitions, dual planes and every endpoint mode occur.
- The ASTC shaders also run in `vulkan_astc` (guest, through the thunk).

## Child DOX Index

None.
