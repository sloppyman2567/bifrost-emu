# Lower same-source EXTR as a rotate (2026-12-15)

AArch64 encodes immediate `ROR` as `EXTR` with identical source registers.
Use the existing immediate rotate lowering for nonzero counts instead of
materializing both shifted halves and ORing them. The old zero-count and
distinct-source paths remain; W writes still clear the upper 32 bits and the
guest flags are unchanged. No host feature or memory behavior changed.

On Ryzen 7 5800X3D, pinned to CPU 3, cache disabled, release baseline
`44513a15`. The shipped test ELF `Tests/Apps/zstd-aarch64` (zstd 1.6.0,
SHA-256 beginning `402981cd22c2`) uses the same hash loop at guest `0x406f80`
during compression and decompression. Four `ROR X4,X4,#33` per 32 bytes now
emit four x86 rotates instead of shift pairs and ORs. The taken native back
edge runs 52 instead of 64 x86 instructions; the block fell from 652 to 612 bytes.

- An independent GCC `-O3` C test models unsigned multiply-add, rotate and
  multiply updates over 1 MiB, with both one serialized accumulator and four
  independent accumulators. Median paired thread CPU time per byte fell
  25.0% and 13.83%, respectively (20/20 pairs in both cases). QEMU, host and
  both JIT versions produced the same checksum.
- Exact zstd `-1 --single-thread -q -c` and `-d -q -c` on 24.6 MB of
  source text and 20.4 MB of synthetic event records: median paired process
  CPU time changed +0.04%/−0.82% and −0.29%/−0.56% (encode/decode; 12
  alternating pairs each). All outputs were byte-identical to QEMU.
  These small whole-workload changes do not establish a general speedup.
