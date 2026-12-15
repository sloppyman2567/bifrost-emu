# Graphics registration at startup (2026-12-15)

`GraphicThunk` now checks a temporary set for each library name instead of scanning
a growing vector. The first row still wins. Against 5d716ae4 the same 7,506 graphics
entries registered in order, with identical names, IDs, ABI flags and trampoline offsets
from the allocated base. `run_thunk_compat.sh` checks for duplicate registrations and
both SDL aliases. Host symbol lookup and EGL initialization are unchanged.

Ryzen 7 5800X3D, CPU 3, SDL2/GL release. Each cell shows median wall time in ms,
from process launch through exit, for 16 alternating pairs. Every pair improved.
The two Android builds use the same Clang 21 (NDK r30, API 21, `-O2`) C program:
parse 128 generated resource entries, sort them, look up a name and hash the result.
The Linux fixture converts SDL surfaces and palettes without a display.

| Guest | Cache off | First record | Replay from segments | Replay after merge |
|---|---:|---:|---:|---:|
| Android, dynamic Bionic | 75.52 → 70.62 | 89.89 → 84.53 | 59.47 → 54.73 | 58.05 → 53.46 |
| Android, static Bionic | 57.86 → 53.24 | 65.39 → 61.21 | 52.27 → 47.14 | 50.82 → 45.84 |
| Linux, `test_sdl_surface_format` | 38.40 → 33.64 | 39.69 → 34.95 | 37.94 → 33.10 | not tested |

Each pair used separate fresh JIT cache directories. Merge preparation was not timed.
The host file cache was warm. These are short process tests, not game frame times.
