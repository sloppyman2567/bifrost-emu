# Keep low-half unsigned byte UABDL in the vector cache (2026-12-15)

The full-vector cache can keep operands and the full 128-bit result of
`UABDL Vd.8H,Vn.8B,Vm.8B` resident. Unsigned byte max minus min is the
exact magnitude (0–255), so the difference is zero-extended after byte
subtraction. The XMM-only path finishes both reads before a destination
alias can overwrite them and leaves guest flags unchanged. High-half,
wider, signed and accumulating forms retain their prior paths.

Ryzen 7 5800X3D, CPU3, base `1ac022fd`, JIT disk cache disabled,
GCC 16.2 AArch64 client with libpng 1.6.48 and zlib 1.3.1. Whole
1536×1024 RGBA decode, eight decodes per process, 14 alternating pairs
per image. Each filter control decodes to the same RGBA bytes as its
paired image. Output hashes matched QEMU and an independent native libpng.

| Input | Baseline ms/image | Candidate ms/image | Paired time delta | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| Textured image, Paeth | 49.431 | 48.361 | −2.17% | 12/14 |
| Tile atlas, Paeth | 31.130 | 30.073 | −3.35% | 13/14 |
| Textured image, Sub | 33.019 | 32.915 | −0.37% | 10/14 |
| Tile atlas, None | 6.129 | 6.154 | +0.05% | 7/14 |

The sampled Paeth loop (libpng `+0x28c88`) covered 36.5% of process
user-cycle samples for the textured image and 58.9% for the atlas.
Its complete emitted block shrank from 3,546 to 3,440 bytes. Static
XMM loads/stores to the guest CPU vector state fell from 139 to 131,
including the cold paths; this is not a count of executed transfers.
This is a workload-specific gain, not a claim about JPEG, games or all PNGs.
