# Fold the zero extension into 32-bit shifts and NOT (2026-12-14)

The last byte of a [table lookup](tagged-scalar-addresses-2026-12-14.md)
needs a mask. NDK r30 Clang 21 at `-Os` emitted `lsl w10,w10,w1; mvn w10,w10;
and x10,x11,x10`. In a static replay, this part of the x86-64 block changed
from five instructions to three:

```asm
; Before
shlx eax,eax,r14d
mov  eax,eax
not  rax
mov  eax,eax
and  rax,rcx

; After
shlx eax,eax,r14d
not  eax
and  rax,rcx
```

The full block shrank from 354 to 349 bytes. This saves two moves **once
per lookup**, not once per byte. The 32-bit shift already clears the upper
half. The NOT must switch to a 32-bit destination before its move can go.

## Checks against 43c5c4bb

A static Clang 23.1.5 `-O2` test generated 1,024 distinct functions, each
doing variable left, logical right and arithmetic right shifts. Across
24 alternating pairs with disk caching off, the JIT emitted 402,409 versus
394,213 bytes for the 32-bit test (−2.04%) and 394,153 versus 394,149 for
the 64-bit control. Those totals include startup code. Median paired changes
in the JIT's compile timer were +0.43% and +0.37%, respectively. The result
is smaller generated code, not a demonstrated compile-time or RSS win.

The dynamic Android test used the same 256 lookup functions and timing
protocol as the linked test, with a primed disk cache per build. The table
shows median paired changes in warm thread CPU time and how often the new
build was faster. Each case used 12 alternating pairs on CPU 3 of a Ryzen 7
5800X3D. Negative means faster.

| Flags | 11 bits | 17 bits | 137 bits |
| --- | ---: | ---: | ---: |
| `-Os` | −3.06% (9/12) | −0.79% (9/12) | +0.09% (5/12) |
| `-Oz` | +0.99% (5/12) | −1.88% (8/12) | +0.31% (5/12) |

Short `-Os` inputs also improved by about 1% in an earlier 28-pair test
against `f3c919ea`. Longer inputs and `-Oz` showed no consistent gain.
These were compiled tests, not gameplay or launch measurements.

## Correctness

- `jit_mulh_shift` forces nonzero upper halves before a constant count
  of 32. When the count folds to zero, all three shifts still need a
  32-bit write. The captured loop kept all three self-moves on pinned
  registers. `jit_nzcv_fault` checked the visible X register and flags
  after the folded shift and after a shift followed by NOT.
- GCC and Clang builds of both tests matched QEMU with default settings
  and with BMI2 shifts, in-place pins, register passing or optimization
  disabled separately. The 13 focused tests, 119 differential fixtures,
  19 threaded oracles and both JIT cache suites passed.
- Two Android replay and verification passes per build and optimization
  level had matching checksums and no verification or typed-record mismatches.
  One warmup during the earlier comparison against `f3c919ea` exited nonzero.
  The driver didn't retain the child's status or stderr. All 60 retries
  on the existing cache paths and 48 with fresh caches succeeded across
  the two builds. The cause remains unknown.
