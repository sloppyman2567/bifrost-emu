# Keep halfword indexed widening multiplies in the vector cache (2026-12-15)

The existing SSE4.1 arithmetic for indexed `SMULL`/`UMULL`, `SMLAL`/`UMLAL`,
`SMLSL`/`UMLSL` (including their upper-half forms) can read and write the
full-vector cache when the sources are 16-bit lanes. The advertised operands
include the accumulator for add/subtract forms. XMM0–2 remain scratch; the
other widths, saturation variants, and CPUs without SSE4.1 keep their paths.

AMD Ryzen 7 5800X3D, CPU3, interleaved fresh Linux processes, JIT disk cache
off, base `9324cba8`. GCC 16.2 AArch64 client runs installed libjpeg-turbo 2.1.5
repeatedly on reproducible generated 2560×1440 JPEGs (both chroma modes,
quality 88). Median thread CPU per image; 14 pairs, eight decodes per process.
Complete output hashes matched the same binary/library on QEMU.

| Input/output | Stock ms/image | Candidate ms/image | Paired time delta | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| 4:2:0 RGB | 38.914 | 37.268 | −3.98% | 14/14 |
| 4:4:4 RGB | 55.829 | 52.324 | −5.62% | 14/14 |
| 4:2:0 grayscale | 26.672 | 26.007 | −2.52% | 13/14 |
| 4:4:4 grayscale | 33.486 | 33.263 | +0.78% | 5/14 |

The actual 4:2:0 RGB library block at `+0x45020` contains eight such
multiply/accumulate operations per 16 pixels. Its entire emitted body
dropped from 2,928 to 2,847 bytes, with 94→62 emitted XMM transfers to/from
guest CPU state. Those are static counts including side exits, not dynamic
memory traffic. The measurements cover this decoder and these images, not
other applications or gameplay.
