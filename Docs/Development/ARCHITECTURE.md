# Architecture

Bifrost runs AArch64 Linux programs and Android apps on x86_64 Linux. This page explains how the parts work together,
then lists where each part lives in the source. You don't need to read all of it: pick the section you're about to change.

- [The whole picture](#the-whole-picture)
- [How a program runs](#how-a-program-runs): start-up, system calls, signals, threads, graphics and sound
- [Guest memory](#guest-memory)
- [How FrostJIT works](#how-frostjit-works): tiers, blocks, registers, threads, code changes, a full cache, bad memory accesses
- [How thunks work](#how-thunks-work): calls into the host's OpenGL, Vulkan and other libraries, and native versions of `memcpy`, zlib's `inflate` and a few more
- [Source map](#source-map): which folder holds what

The [JIT guide](../../External/frostjit/Docs/JIT.md) has the rules for changing the compiler. Read it before you do.

A few words come up all the time:

| Word | Meaning |
|---|---|
| Guest, host | The ARM64 program being run, and the x86_64 machine it runs on |
| Block | A short run of guest instructions that FrostJIT translates and runs as one piece |
| Tier | One of the four ways FrostJIT translates a block, from quick to thorough |
| Dispatcher | The C++ code that finds the block for the current guest address and runs it (`FrostJIT::run_block`) |
| Publish, retire | Put a finished block in the shared tables so threads can run it, and take it out again |
| Thunk | A small guest function that stands for one in a host library, with the host code behind it |
| Chain | Jump from one block straight to the next without going back to the dispatcher |

## The whole picture

```mermaid
flowchart LR
    APK["Android APK"] --> Asgard["Asgard: install and launch"]
    Asgard --> Loader["Guest ELF loader"]
    ELF["ARM64 Linux program"] --> Loader
    Loader --> Decoder
    Decoder --> IR["IR translator<br/>+ passes"]
    IR --> JIT["FrostJIT<br/>x86_64 codegen"]
    Decoder --> Interp["Reference interpreter"]
    JIT <-->|"fallback, verify"| Interp
    JIT --> Sys["Syscalls + Yggdrasil VFS"]
    Interp --> Sys
    JIT --> Thunks["GL / Vulkan / SDL / audio thunks"]
    Interp --> Thunks
    Sys --> Host[("x86_64 Linux host")]
    Thunks --> Host
```

There are two layers:

- **The CPU core** in `External/frostjit/` runs ARM64 code. It holds FrostJIT, the reference interpreter and guest
  memory. It knows nothing about Linux or Android, and it also builds on its own as a library (`libfrostjit.a`).
  It has [its own repository](https://github.com/sloppyman2567/FrostJIT), kept here as a git subtree.
- **Bifrost** in `Source/` is everything around it: the loader, system calls, files, signals, graphics, sound and the
  Android runtime.

The core calls Bifrost through one interface, `ExecutionContext`, plus four small functions in `HostHooks.hpp`.
Bifrost's `Emulator` class implements that interface. The standalone library implements it too, in `Source/FrostCPU/`.

The interpreter is the reference. It runs one instruction at a time and is slow, but it's simple enough to trust.
FrostJIT hands it any instruction it can't translate, and tests compare the two.

A guest rootfs is not a security sandbox; see [guest trust](../Project/SECURITY.md#guest-trust).

## How a program runs

### Start-up

`Source/Main.cpp` reads the options and creates an `Emulator`. The emulator reserves the guest's address space, loads the
program and its dynamic linker, and builds the first stack. Then `Emulator::run()` starts the main thread.

- An Android app goes through Asgard first, which installs the APK and prepares the runtime files. The emulator itself
  then starts an Android launcher program like any other guest program, and Bionic's `linker64` loads the libraries.
- A Linux program runs the `ld.so` from its rootfs.

### The run loop

Every guest thread is one host thread with its own `CPU` object, which holds that thread's guest registers. The main
thread loops in `Emulator::run()`, the others in `thread_entry()` (`Source/System/Core/Threads.cpp`). Each round does
the same things:

1. Run guest code with `FrostJIT::run_block()`, or one instruction with `Emulator::step()` when the JIT is off.
2. Turn a bad memory access into the guest's SIGSEGV or SIGBUS, and an invalid instruction into SIGILL.
3. Now and then, deliver signals that are waiting.

One call to `run_block()` can run millions of instructions, since blocks chain to each other. It comes back when a
block has no known next block, at a system call, or when something asks the thread to stop.

### System calls

Translated code doesn't call the kernel. A block that reaches `SVC` saves the guest state, notes the address in
`cpu.jit_svc_pc` and returns. The next `run_block()` call then runs `Emulator::syscall()`.

It works that way because a system call can wait for a long time. A thread that sleeps in one has no translated code on
its stack, so old code can be freed while it sleeps.

Two kinds of call skip that and run straight from translated code, because they're short and very frequent: calls into
host libraries (number `0x1000`) and clock reads through the vDSO.

`Syscalls.cpp` delivers waiting signals first, then passes the call to the [family](#syscall-families) that owns it. Paths
go through the Yggdrasil VFS, which decides what the guest sees at `/proc`, `/dev` and in its rootfs. A bad pointer in an
argument gives the guest `EFAULT`.

### Signals

A host signal handler can interrupt any code, so it never touches guest state. It puts the signal in a queue and asks
translated code to stop. The run loop, or the start of the next system call, builds the signal frame on the guest's
stack and moves the guest to its handler. A thread that's waiting in the kernel is woken up so it can do the same.

### Threads, fork and exec

- **New thread:** a new host thread that shares guest memory and FrostJIT. The first one switches FrostJIT to its
  [multithreaded mode](#one-thread-or-many).
- **Fork:** a real host `fork()`. It takes every lock the child will need first, so the child can keep all the
  translations its parent made. Android apps start faster because of this. If the locks can't be taken within 3 seconds,
  the child runs in the interpreter until it calls exec.
- **Exec:** stops the other threads, loads the new program into the same process and starts with an empty FrostJIT.

### Graphics and sound

OpenGL, Vulkan, SDL and window-system calls run in the host's own libraries, through [thunks](#how-thunks-work).

Sound uses thunks too, but they don't end in the host's sound library. Bifrost mixes all guest streams itself and plays one
stereo stream. [Host integration](HOST_INTEGRATION.md) has the details and the switches of both.

## Guest memory

The guest's whole address space is one big host reservation, called the window: 64 TiB if the host allows it, and at least
512 GiB. Guest address `x` is host address `window + x`, so an ordinary load or store is one x86 instruction.

- The host kernel does the real work. Guest `mmap`, `mprotect` and file mappings become host mappings inside the window,
  with matching permissions.
- `Memory` keeps its own list of mappings for things like `/proc/self/maps`, and one byte of flags per page that can be
  read without a lock.
- Just below the window is a 1 GiB gap that can't be accessed. A guest address slightly below zero lands there and faults,
  instead of reaching other host memory. A page before the gap holds the limits that translated code compares addresses with.
- The program, its heap and the main stack normally live in the first 4 GiB.

ARM hardware ignores the top byte of a data address, and Android's allocator keeps a tag there. Bifrost does the same for
Android apps, and for a Linux program once it turns on tagged addresses. The
[JIT guide](../../External/frostjit/Docs/JIT.md#registered-native-memory-faults) says where FrostJIT removes the tag.

Exclusive loads and stores (`LDXR`, `STXR`) share one monitor, `ExclusiveMonitor.hpp`. The interpreter and FrostJIT both
use it, so change them together.

## How FrostJIT works

FrostJIT translates a block the first time the guest reaches it, keeps the result and runs that from then on. Code that
runs often is translated again, and better.

### The tiers

A lot of code runs only a few times, so the first translation is quick and later ones try harder. FrostJIT has four ways to
translate a block, called tiers:

```mermaid
flowchart LR
    New["New code"] --> Covered{"Quick start<br/>covers it?"}
    Covered -->|yes| Quick["Quick start"]
    Covered -->|no| Lean["Lean"]
    Quick -->|"2,048 entries"| Carry["Carry"]
    Lean -->|"2,048 entries"| Carry
    Carry -->|"path goes on<br/>(only with regions on)"| Region["Region"]
```

| Tier | Gets | A block holds | On by default |
|---|---|---|---|
| Quick start | New code it covers | Up to 64 instructions, no further than the first branch | Yes |
| Lean | New code quick start doesn't cover | Up to 32 instructions, or 64 for a loop | Always |
| Carry | Blocks entered 2,048 times | Up to 64 instructions, past up to six forward conditional branches | Yes |
| Regions | Hot paths that go on where a Carry block ends | Up to 128 instructions, through calls and returns | No |

- **Quick start** turns each instruction into x86 on its own, without IR, optimizer or register allocator. A program that is
  mostly new code runs about three times faster with it. The code itself is slower than Lean's. It covers the common integer, memory,
  branch and scalar floating-point instructions and a few vector ones. Any other instruction ends the block.
- **Lean** uses the full compiler, with IR and optimizer. A block ends at a branch or a system call, where another block already
  starts, or when it gets too long (32 instructions, or two that need the interpreter). A short loop back to its own start may be twice
  as long. It stays one block, so repeating it is one jump. In a program with several threads, a loop of up to 12 plain integer
  instructions that runs for many passes gets its body twice, so it checks half as often whether it has to stop.
- **Carry** is the same compiler with more freedom. A block goes on past forward conditional branches, whose other sides become exits
  from the middle of the block. It can also follow a short jump, or one call and its return. Longer blocks help because guest
  registers can stay in x86 registers across what used to be a block edge. A Lean block that Carry wouldn't change stays as it is.
- **Regions** are longer Carry blocks (`BIFROST_REGIONS=1`). A region follows calls up to 8 deep, their returns, jumps and the usual
  target of an indirect branch. It ends at a backward branch, or where fewer than half of its passes would still be on the path.

### How a block moves up

Every quick start block, and every Lean block that Carry would change, counts its entries. When the 2,048 are used up,
`carry_promote()` in `HotSide.cpp` retires the block, and the next visit translates it with Carry.

Carry has to know which side of a branch is the common one. Quick start blocks also count how often the branch at their end was
taken. `carry_promote()` reads those counts along the path ahead, so Carry can follow the right side in its first translation.

If a branch has no count, the Carry block counts its own exits for 1,024 passes. If one of them turns out to be the common path,
the block is translated again to follow that side. This happens at most three times.

With regions on, quick start blocks also note where the indirect branch at their end usually goes. If the counts cover the
path, the first Carry translation is already the region. If not, a Carry block that looks worth it counts another 1,024 entries
first.

The [JIT guide](../../External/frostjit/Docs/JIT.md#tiers) has the details and the switches.

### From guest code to x86 code

```mermaid
flowchart TB
    Miss["No block for this address"] --> New{"New code that<br/>quick start covers?"}
    New -->|yes| Quick["Quick start<br/>decode, write x86"]
    New -->|no| Form["1. Form the block<br/>decode, build IR"]
    Form --> Mostly{"Mostly instructions<br/>it can't translate?"}
    Mostly -->|yes| Interp["Mark it: always interpret"]
    Mostly -->|no| Opt["2. Optimize the IR"]
    Opt --> Plan["3. Plan frame, registers<br/>and each operation"]
    Plan --> Emit["4. Emit entry, body,<br/>exits and cold code"]
    Emit --> Pub["5. Publish and chain"]
    Quick --> Pub
    Pub --> Run["Run"]
    Run -->|"entered 2,048 times"| Carry["Translate again with Carry"]
    Carry --> Form
```

`translate_block()` in `BlockCompiler.cpp` runs these stages, and `BlockBuild` is the struct they share. Lean, Carry and regions
take all five. Quick start (`QuickStart.cpp`) has one stage of its own in place of the first four. The entry code is
written before the plan for each operation is made, since that plan depends on which registers a loop keeps.

| Stage | What happens | Files |
|---|---|---|
| Form | Read guest instructions, decide where the block ends, turn each one into a few IR operations | `BlockFormation.cpp`, `IR/Translate/` |
| Optimize | Fold constants, reuse values already loaded, drop writes and results nobody reads, move a compare next to whatever reads its result | `IR/Passes/Optimize.cpp` |
| Plan | Pick which registers stay loaded, and which operations can be merged into one x86 instruction | `BlockFrame.cpp`, `LeanPrescan.cpp`, `RegisterPassing.cpp` |
| Emit | Write x86 code for each operation, then the exits, then the rarely used code after them | `BlockPrologue.cpp`, `CodeGen/`, `BlockEpilogue.cpp`, `SideExit.cpp` |
| Publish | Put the block in the tables and link it with its neighbours | `CodeCache.cpp`, `Compilers.cpp` |

The IR is a flat list of small operations such as "load guest register", "add" and "store to memory". `IR/Ops.def` has
one row for each, saying what it reads, what it writes and what the optimizer may assume. The passes ask that table
instead of keeping their own lists.

### Registers

| x86 register | Holds |
|---|---|
| `RBX` | The guest's `CPU` object (plus 128, so that the common fields need shorter instructions) |
| `R10` | The start of the guest memory window |
| `RBP`, `RSP` | The stack frame. Chained blocks share one 32 KiB frame, so a jump between blocks doesn't set one up |
| The other 12 | Guest registers and temporary values, as the allocator decides |
| `XMM3`–`XMM15` | Guest vector and floating-point registers |
| `XMM0`–`XMM2` | Scratch inside one operation |

Inside a block, the newest value of a guest register may exist only in an x86 register. At every exit it's written back to
the `CPU` object, so the next block, the interpreter or the guest's signal handler finds it there. Two shortcuts bend
that rule:

- A chained jump doesn't store the guest address. A block that needs it stores it on entry.
- Guest flags aren't stored when the code that runs next overwrites them first. The block remembers which instructions
  that was based on, and goes away if they change.

A loop keeps its busiest guest registers in fixed x86 registers from one pass to the next. A block can also leave copies
of guest registers in x86 registers for the block it chains to, which then skips loading them.

Quick start keeps no registers for a loop and passes none to the next block. It holds them only to save loads, and stores its
results in the `CPU` object before the block can be left.

### Getting to the next block

From cheapest to most expensive:

1. **The block's own loop.** A jump back inside the block, past its entry code.
2. **A chained jump.** The next address is known, so the exit jumps straight there.
3. **An indirect branch** (`RET`, `BR`, `BLR`). Translated code looks the target up in a small table that belongs to the
   thread. With many threads, a `RET` that goes back to the call it belongs to skips the table: the call was a host
   `call`, and the `RET` is a host `ret`. Inside a region, a branch to its usual target is one compare.
4. **The dispatcher.** It tries the last block it ran, then a per-thread cache, then the shared table under a read lock.
5. **A translation**, if there's no block yet.

A block has several entry points for this: the full one for the dispatcher, one past the frame set-up for chained jumps,
one past the register loads for a neighbour that passes them, and the loop's own.

### One thread or many

FrostJIT starts out in single-thread mode and switches when the guest is about to start its second thread. The switch
throws away every translation and can't be undone.

| | One thread | Many threads |
|---|---|---|
| Chaining | Patches the jump into the code | Each exit already has its jump; only the 4 bytes that say where it goes change |
| Translating | With the table lock held | Up to 16 threads at once, each writing to its own 256 KiB piece of the cache |
| Stopping a loop | The loop reads a page next to the code; making that page unreadable stops it | The loop compares a counter, which a timer moves every millisecond |

When many threads run, a translation goes like this:

1. The thread claims a compiler from a pool. If another thread is already translating the same address, it waits for that
   result instead.
2. It translates without holding a lock. Everything it makes stays in its compiler.
3. It takes the table lock and checks that the guest code didn't change meanwhile. If it did, it translates again with the
   lock held.
4. It moves the result into the shared tables and points the exits that lead to it at the new code.

The object everyone shares is called the core. The compilers are `FrostJIT` objects too, but they only borrow its buffer
and tables.

### Locks

| Lock | Protects |
|---|---|
| `blocks_mutex_` | The block table and the tables beside it. Shared to look up, exclusive to publish or retire. Never held while guest code runs |
| One mutex per shard of `mt_targets_` | The lists of exits that lead to an address |
| `pool_mutex_` | Which compilers are busy, and with what. Never held while translating |
| `lease_mutex_` | Which pieces of the code cache are in use |
| `compile_mutex_` | Translation itself, where only one thread may translate at a time |
| `compile_invalidations_mu_` | Each compiler's list of guest code that changed while it was working |
| `compilers_release_mu_` | The list of compilers, while an old code cache is thrown away. Shared to walk the list |
| `recycler_mutex_` | The worker that clears out old code and prepares memory for new code |

A fork copies only the thread that called it, so a lock another thread holds would stay locked in the child forever.
`Runtime/Host/Fork.cpp` waits until nobody is using these, and the child makes new ones. A new lock belongs there too.

### When guest code changes

On ARM, a program that writes new code must also run cache instructions before it jumps there. FrostJIT relies on that and
doesn't watch ordinary stores. It hears about changes from those instructions and from `mmap`, `munmap`, `mprotect`,
`mremap` and `madvise`.

`invalidate_range()` finds the blocks made from that range and retires them. After a cache instruction or `mprotect`, it
keeps a block whose guest instructions are still the same.

Retiring a block takes it out of the tables and undoes the jumps that led to it. Its address also goes on a list that
each thread reads at its next dispatch, to clean its own caches. The x86 code itself stays where it is, because another
thread may still be running it.

### When the code cache is full

The cache holds 512 MiB by default. When a sixteenth is left, FrostJIT retires the oldest pieces, up to an eighth of the
cache at a time. With many threads, a worker thread does this. A piece is used again only after every thread has been back
in the dispatcher or is waiting in a system call, so nobody can still be inside it.

If a thread stays in translated code too long for that, new blocks run in the interpreter for a while. As a last resort
`Emulator::renew_jit()` starts a fresh FrostJIT, and the old one is freed once no thread uses it.

### When a memory access is bad

Most loads and stores have no check in front of them. The host's own memory protection catches bad ones:

1. The host raises SIGSEGV or SIGBUS inside translated code.
2. The signal handler looks up the x86 address. FrostJIT recorded each such access together with its recovery code.
3. The thread continues in the recovery code, which writes the guest registers back as they were at that instruction.
4. The interpreter runs that one instruction again. It either works this time or raises the guest's own signal.

That's why the order of guest writes around a memory access matters in the compiler: recovery must see exactly the state
the guest would have had.

### Between launches

`--jit-disk-cache` saves Lean translations of code that came from files, so the next launch can load them instead of
translating with quick start or Lean. A loaded block gets Carry after 5,120 entries. The cache is experimental and off by
default. See the [JIT guide](../../External/frostjit/Docs/JIT.md#persistent-translation-cache).

### Adding an instruction

1. Teach the shared decoder (`Interpreter/Decoder/`) and the interpreter. The program now works, because FrostJIT calls
   the interpreter for instructions it has no translation for.
2. If it's worth translating, build it from existing IR operations in `IR/Translate/`.
3. If those can't express it, add a row to `Ops.def`, a factory in `Factories.hpp`, a check in `Validate.cpp` and the x86
   code in `CodeGen/`.
4. If new code uses it a lot, teach quick start too (`covers()` and `emit()` in `QuickStart.cpp`). Without that, a block that starts
   with it is a Lean block.
5. Add a guest test and run `make verify`, which compares translated code with the interpreter. Quick start is off in that
   comparison: `Scripts/Testing/test_jit_quick_start.sh` covers it.

### FrostJIT's folders

Everything here is under `External/frostjit/Source/FrostJIT/`. Other code runs a JIT through
`Runtime/Host/EmulatorBridge.hpp`. `Compiler/FrostJIT.hpp` is private: outside the JIT only Bifrost's `JitBridge.cpp` and a
few tests include it, so changing it doesn't rebuild everything else. The core includes only its own headers
(`make core-include-check`).

| Folder | What it holds |
|---|---|
| `IR/` | `Ops.def` (every operation), `OpInfo.hpp` (the lookup table made from it), `IR.hpp`, the typed parameters (`Parameters.hpp`, `Factories.hpp`), `Translate/` and `Passes/` |
| `Compiler/` | The stages of a translation, quick start (`QuickStart.cpp`), side exits, flags and calls to C++ helpers. `BlockAnalysis.cpp` predicts interpreter steps and finds flag writes nobody reads. `VerificationStores.cpp` serves only `BIFROST_JIT_VERIFY` |
| `CodeGen/` | x86 code for each operation: `Integer/` (arithmetic, memory, branches, atomics), `FloatSIMD/`, and `Native/` for vector instructions and structure loads that pass through the IR whole |
| `RegisterAlloc/`, `Backend/` | The register allocator, the x86 encoder, CPU feature detection and the list of register roles |
| `Carry/` | What decides when a block moves up a tier: entry and exit counts, the switch to Carry and to regions (`HotSide.cpp`, `CarryProfile.hpp`), the rules for short loops (`HotLoop.hpp`), and a report of hot loops (`LoopReport.cpp`) |
| `Runtime/Dispatch/` | The dispatcher, per-thread caches, calls from translated code into the interpreter, and stopping loops |
| `Runtime/CodeCache/` | The code buffer, the block tables and their containers (`GrowingTables.hpp`, `CodeIndex.hpp`, `PcFilter.hpp`), compiling on several threads, retiring, and reusing old code (`CodeRecycling.cpp`, `Generations.cpp`) |
| `Runtime/DiskCache/` | The cache between launches: recording, relocation and the files |
| `Runtime/Host/` | The interface to the host, fault recovery and fork |
| `Runtime/Profiling/` | Counters, memory statistics and the `BIFROST_PROF` sampler |

The `FrostJIT` class inherits its state in parts, one header per subject. The list is at the top of `Compiler/FrostJIT.hpp`.

Bifrost's half of the boundary is `Source/System/Core/Emulator/JitBridge.cpp`. `WaitProfile.cpp` in `Source/System/Core/`
adds the time threads spend waiting to the `BIFROST_PROF` report, and `TracyProfile.cpp` beside it is the optional Tracy
timeline (`make USE_TRACY=1`). [Profiling](PROFILING.md) explains how to use them.

## How thunks work

Translating a graphics driver would be slow, and the guest has none for your card anyway. So the guest's OpenGL and Vulkan
calls leave the emulator and run in the host's driver. A thunk is the bridge for one function.

### From the guest to the host

```mermaid
flowchart LR
    Guest["Guest code calls<br/>vkCmdDraw"] --> Stub["Trampoline<br/>x9 = function number<br/>x8 = 0x1000, SVC"]
    Stub --> Dispatch["Host dispatcher<br/>finds the entry"]
    Dispatch --> Args["Convert the arguments"]
    Args --> Driver[("Host driver")]
    Driver --> Back["Copy results back"]
    Back --> Guest
```

1. **The guest finds a trampoline.** It's four instructions in guest memory: put the function's number in `x9` and `0x1000` in `x8`, `SVC`, return.
   A Linux program gets them from a small library that Bifrost builds in place of `libGL`, `libSDL2` or `libvulkan`. On Android,
   Bifrost's own versions of the system libraries (`Guest/Android/Adapters/`) ask for them by name with call `0x100D`.
2. **Translated code calls the host directly.** A thunk call doesn't leave the block the way a system call does.
3. **The number picks the owner.** The graphics, audio and display thunks each have their own range of numbers.
4. **The owner converts the arguments, makes the call and puts the result in the guest's registers.** Most guest pointers only need the window's base
   added, since guest memory is host memory at another address. Memory that isn't one accessible piece on the host is copied
   to a buffer first, and back afterwards.

If the driver doesn't have a function, looking it up gives the guest NULL, as on a real system. The exception is EGL in
Android apps, where Android's own library always has the function.

### Where the functions come from

The functions are rows in a table, `Tools/CodeGen/thunk_dp.txt`. A row names the function, its libraries, the kind of each argument
and, if it needs one, a policy: the special treatment it gets. `make opgen-thunk` turns the table into
`Include/Generated/ThunkTable.hpp`. Khronos publishes its APIs as XML files, and the scripts use those copies in `ThirdParty/`:

| API | What the scripts do |
|---|---|
| Vulkan | `vkmarshalgen.py` works out from `vk.xml` how each command's arguments and structures cross. `vkcoverage.py` writes the rows |
| OpenGL, OpenGL ES | `glcoverage.py` writes rows from `gl.xml` for extension commands and for core ones that have none. `glxmlcheck.py` checks all rows, also those written by hand |
| EGL, SDL | Written by hand. `eglcheck.py` checks the EGL rows against `egl.xml` |
| Wayland | `wlgen.py` generates its tables from the protocol files |

An extension with a command or structure that can't cross is left out of the list the guest sees, because a game calls what an
extension promises without checking. `make generated-check` fails when a table and its source disagree.

### OpenGL

`GraphicThunk` remembers a little state for each OpenGL context, in `GLStateTracker`. It needs that to know what an argument means: the same
parameter is a pointer or an offset, depending on whether a buffer is bound. It also lets it skip a bind that changes nothing. Questions about
the state (`glGet`) always go to the driver.

A mapped buffer is a copy in guest memory. It starts with what the buffer holds, unless the program throws that away. Bifrost copies what the guest wrote to the driver when the buffer is flushed or unmapped. For a
buffer that stays mapped, it does that before a draw.

### Vulkan

Nearly every Vulkan command takes the same path, `VulkanCall.cpp`, and follows the plan generated for it. A recording thread makes
thousands of these calls per frame, so the path compares no names, normally takes no lock, and doesn't allocate for an ordinary call.

- **Arguments:** the driver reads plain data right where it is in guest memory. Only a structure with a pointer in it is copied, with
  the pointer changed (`VulkanStaging.cpp`). There's no limit on how long a list can be.
- **Which driver function:** Vulkan 1.0 commands use the loader's. Newer ones and extensions are asked of the driver, once per device
  (`VulkanHostFunctions.cpp`). A command the device doesn't have is refused instead of crashing the game.
- **Handles:** Bifrost remembers the command buffers, render passes, framebuffers and descriptor sets the game made. A call with one the game never made or already
  freed is refused, because some drivers crash on it.
- **Mapped memory:** where the driver has `VK_EXT_map_memory_placed`, it maps the memory straight into the guest's window and nothing is
  copied (`VulkanPlacedMemory.cpp`). Otherwise the guest gets a copy, which Bifrost brings up to date around each submit and wait.
- **Textures:** phone games use ASTC and ETC2, which many PC cards can't read. Bifrost says they're supported and converts them with a
  compute shader, or on the CPU if that isn't possible (`VulkanTextures.cpp`).

A few commands can't follow a plan and have code of their own in `Vulkan.cpp`: function lookups, presents, and allocating and mapping memory. `HAND_ARMS` in
`vkmarshalgen.py` lists them, each with the reason.

### An Android game's frame

- **Vulkan:** Android's own Vulkan loader stays in charge of the game's swapchain, with Bifrost's driver module (`vulkan_hal.c`) below it. When a
  frame is done, the module hands its image to the host. The graphics card copies it to a second swapchain, on the real window
  (`AndroidFrame.cpp`, `Android/Window/VulkanWindow.cpp`). The pixels never pass through the CPU.
- **OpenGL ES:** the game normally draws straight into the host window's surface, so a swap shows the frame.

Both wait for the game's next display tick before the frame goes out (`PresentPacer`). A frame that's late goes out at once. A game
that runs slower than the clock but on its ticks, such as one at 30 FPS, is always late: its frames are held a few milliseconds so that they go out evenly.

### memcpy, zlib and other native library functions

A few functions that programs call all the time run natively too, but not through a trampoline. The guest's own library stays loaded
and nothing in it is changed. Bifrost knows where such a function starts, and when FrostJIT translates that block, it puts a shortcut
in front:

| Function | What the shortcut does | When the guest's code runs instead |
|---|---|---|
| `memcpy`, `memmove`, `memset` | Calls the host's version | Under 1 KiB, where the call costs more than it saves. Also if part of the memory isn't accessible, or a `memcpy` overlaps itself |
| zlib's `inflate`, in Android's `libz.so` | The host unpacks the data | If it's a stream or a build of zlib that Bifrost doesn't recognize |
| `pthread_mutex_lock`, `pthread_mutex_unlock` in Android's libc | A few x86 instructions take or release a free mutex, without a call | If another thread holds the mutex or waits for it |
| `sincosf` in Android's math library | The same calculation as x86 instructions, with the same bits as result | For very small or large angles and unusual rounding modes |

**zlib** unpacks the compressed files inside an APK, so games use it a lot while they load. Only unpacking (`inflate`) is native. Packing and everything
else in the library stays the guest's. The host runs Android's own zlib source (`ThirdParty/zlib/`) with a faster inner loop
(`Source/System/Core/Inflate/`). It works on the guest's own stream, which is complete after every call, so the host and the guest's code can
take turns on the same file. A Linux program's zlib isn't replaced.

The guest's code is always there to fall back on, and it also raises the fault if a pointer is bad. For the mutexes, `sincosf` and `inflate`,
Bifrost first checks that the library is a build it knows. `BIFROST_NO_NATIVE_LIBC=1` turns all of these off, to compare.
The [JIT guide](../../External/frostjit/Docs/JIT.md#host-native-memcpy-memmove-memset-and-inflate) has the exact rules.

### Adding a function to a table

1. **Vulkan:** update `vk.xml`, then run `make vkmarshal`, `make vkcoverage` and `make opgen-thunk` in that order. If the command
   can't follow a plan, add it to `HAND_ARMS`, give it a `VK_ARM` row and write its code in `Vulkan.cpp`.
2. **Anything else:** add a row to `thunk_dp.txt` and run `make opgen-thunk`. Give it a policy if a pointer in it leads to more pointers,
   or if it takes a callback: the host must never call guest code directly.
3. Run `make generated-check`, and test with a guest program that calls the function.

Read `Source/System/Graphics/AGENTS.md` first. It has the exact rules.

## Source map

Paths are relative to the repository root.

| Responsibility | Directory and entry points |
|---|---|
| CLI and configuration | `Source/Main.cpp`, `Source/System/Core/Config.cpp` |
| Emulator startup and lifetime | `Source/System/Core/Emulator/`: `Lifecycle.cpp` (the run loop), `ElfLoading.cpp`, `GuestStartup.cpp` (environment, vDSO, first stack), `Android.cpp`, `ThunkWiring.cpp`, `GuestTimers.cpp` (POSIX timers), `GuestChildren.cpp`, `ResourceLimits.cpp`, `MemoryBreakdown.cpp` (memory report) |
| Guest threads and fork | `Source/System/Core/Threads.cpp`, locks whose owner ends in `RobustList.cpp`; the clone and futex calls are in `Source/System/Syscalls/Process/Threads.cpp`, exec in `Exec.cpp` beside it |
| Guest signals and waiting | `Source/System/Core/Signals.cpp`, `HostSignalQueue.hpp` (signals from the host until a guest thread takes them), `BlockingSyscall.*` (host calls that wait, without losing a signal that arrives just before) |
| Decode and reference execution | `External/frostjit/Source/Interpreter/Decoder/`, `Core/` (`Interpreter.hpp` entry points), `FloatSIMD/` |
| Host-native `memcpy`/`memmove`/`memset` | `Source/System/Core/NativeLibc.cpp` (registry and host routines; the header `NativeLibc.hpp` is the core's), `Source/System/Loader/DynamicLinker/Symbols.cpp` (symbols), `External/frostjit/Source/FrostJIT/Compiler/CallHelpers.cpp` (`emit_native_libc_entry`); see the [JIT guide](../../External/frostjit/Docs/JIT.md#host-native-memcpy-memmove-memset-and-inflate) |
| Free Bionic mutexes | `External/frostjit/Source/FrostJIT/CodeGen/Native/NativeMutex.cpp` (the emitted code), `Source/System/Core/NativeLibc.cpp` (which builds of Bionic are known) |
| Bionic's `sincosf` | `External/frostjit/Source/FrostJIT/CodeGen/Native/NativeSinCos.cpp` (the emitted code), `Source/System/Core/NativeLibc.cpp` (which builds are known) |
| Host-native `inflate` for Android's `libz.so` | `Source/System/Core/Inflate/`: `NativeInflate.cpp` (finds the library, checks and runs a call), `FastLoop.cpp` (the decoding loop), `ZlibInflate.cpp`, `ZlibTables.cpp` and `Checksums.cpp` (Android's zlib source from `ThirdParty/zlib/`); `Source/System/Core/MappedElf.cpp` reads the libraries the guest's linker mapped |
| LL/SC exclusive monitor | `External/frostjit/Source/System/Core/ExclusiveMonitor.hpp` (shared by the interpreter, the JIT helpers and `External/frostjit/Source/FrostJIT/CodeGen/Integer/Atomics.cpp`) |
| FrostJIT | `External/frostjit/Source/FrostJIT/`; see [its folders](#frostjits-folders) |
| Guest address space and mappings | `External/frostjit/Source/System/Memory/`: `Memory.cpp` (mapping index, access, file backing), `Allocation.cpp`, `Discard.cpp` (madvise, userfaultfd), `HostUserfault.cpp` (the host kernel's userfaultfd behind it) |
| ELF and dynamic linking | `Source/System/Loader/ElfLoader.cpp`, `DynamicLinker/` |
| Linux syscall dispatch | `Source/System/Syscalls/Syscalls.cpp`; families in `Files/`, `Process/`, `Memory.cpp`, `Time.cpp`, `Compatibility.cpp`; Bifrost-private calls in `HostCalls/` |
| Guest tracing | `Source/System/Core/GuestDebugger.*`: fork-family task ownership, cooperative ptrace stops, memory/regset commands, wait events and related-task procfs status |
| Guest filesystem and devices | `Source/System/VFS/`: `VFS.cpp`, `HostPaths.cpp`, `Nodes/`, `Pseudo/` |
| Android runtime integration | `Source/System/Android/`: `Binder/`, `Media/` (realm codec services, Goldfish media transport, host decoders), `Package/` (`bifrost-emu app.apk` hands the file to Asgard), `Properties/`, `Services/`, `Surface/`, `Window/` (SDL3 window backend, layers on X11, `WheelGestures`, `PadCursor`); guest-side code lives in `Guest/Android/` |
| Guest-side code | `Guest/Android/` Bionic adapters, launchers and managed framework; `Guest/VDSO/` vDSO source; see [Guest code](#guest-code) |
| Graphics and display | `Source/System/Graphics/`: `Display/`, `Input/`, `Thunks/`, `TextureCodec/` (ASTC to BC7, ETC2 to RGBA8) |
| Host audio and API forwarding | `Source/System/Audio/Audio.cpp` (the mixer, with `StereoDownmix.hpp`, `StreamResampler.hpp` and `StreamDeclick.hpp`), `AudioThunk/` |
| Embedding interfaces | `Include/Bifrost/` C++ API, `Source/System/API/` C API and native bridge |
| Standalone CPU library | `External/frostjit/Source/FrostCPU/`, `External/frostjit/Include/FrostJIT/` (`FrostCPU.hpp`, `frost_cpu.h`): each `frost::CPU` has private registers and events, and siblings share guest memory and FrostJIT. `make frostlib` / `make lib-frost` builds `libfrostjit.a`, `make test-frost-cpu` runs its host test, and `make test-frost-run` runs the JIT fixtures on `frost-run` (`External/frostjit/Tests/FrostRun/`), a static-program runner on the public API |

Headers that describe an implementation live beside it under `Source/`; public C++ headers live in
`Include/Bifrost/`. C/C++ includes use paths relative to `Source/` or `Include/`,
for example `FrostJIT/Compiler/FrostJIT.hpp` and `Bifrost/Emulator.hpp`.
`Include/Generated/` contains committed generated tables, not hand-written APIs.

## Host adapters and the dynamic linker

Large host adapters are split by the APIs or protocols they implement. Paths here are relative to `Source/System/`.

**Sound**

- `Audio/AudioThunk/`: `AudioThunk.cpp` registers the functions, `Streams.cpp` holds queues and callbacks, and SDL, ALSA,
  Pulse, OpenAL, OpenSL and AAudio have a file each.

**Graphics**

- `Graphics/Thunks/GraphicThunk/`: OpenGL, EGL and SDL. `GraphicThunk.cpp` registers the functions, `Dispatch.cpp` handles
  ordinary calls and `SpecialPolicies.cpp` the ones that need more. Others by subject: floating-point arguments
  (`FloatABI.cpp`), callbacks (`Callbacks.cpp`), the extension list the guest sees (`ExtensionFilter.cpp`), Android buffers
  and fences (`AndroidBufferImages.cpp`, `AndroidNativeFences.cpp`), OpenGL ES 1 (`Gles1Contexts.cpp`) and ETC and ASTC
  textures (`CompressedTextures.cpp`).
- `Graphics/Thunks/DisplayThunk/`: Vulkan and Wayland. `VulkanCall.cpp` runs a Vulkan command with the argument plan generated
  from `vk.xml`, `VulkanStaging.cpp` hands its structures to the driver, `VulkanHostFunctions.cpp` finds the driver's function
  for each device, `VulkanHandleMap.hpp` looks up handles without a lock, and `Vulkan.cpp` has the commands that need code of their own
  (memory maps, presents, lookups). `Wayland.cpp` and `Proxy.cpp` serve Wayland and X11.
  `AndroidFrame.cpp` takes an Android app's finished frame to the swapchain on its window (`Android/Window/VulkanWindow.cpp`).
  `VulkanPlacedMemory.cpp` maps Vulkan memory straight into the guest window and `VulkanTextures.cpp` keeps ASTC images as
  BC7 and ETC2 images uncompressed on hosts without those formats.
- `Graphics/TextureCodec/`: the ETC1/ETC2 and ASTC decoders and the BC7 encoder, on the CPU and as shaders in `Shaders/`
  (compiled into `Include/Generated/TextureCodecSpirv.hpp`). It uses no Vulkan or guest types; see its `AGENTS.md`.
- `Graphics/Display/DisplayProxy/`: SDL windows (`HostWindow.cpp`), X11 and Wayland forwarding. The files implement one
  `DisplayProxy` class and share its state.

**Loading programs**

- `Core/Emulator/ElfLoading.cpp` picks the linker. Android programs use Bionic's `linker64`. Linux programs
  [run their own `ld.so` by default](ROOTFS.md#choose-the-linux-dynamic-linker), the one `PT_INTERP` names in the guest
  rootfs, after a guest `execve` too (`Syscalls/Process/Exec.cpp`). Static programs need none. `--native-ld` picks the
  deprecated built-in linker, for the first program only.
- `Loader/ThunkStub.cpp`: builds the small guest library a guest `ld.so` opens in place of libGL, libSDL2 or libvulkan.
- `Loader/DynamicLinker/`: the built-in linker. Parsing, library search, symbols, relocations, dlopen, stubs that name
  missing functions, glibc patches, ld-linux shims and thread TLS.
- `Loader/RootfsDiscovery.cpp`: finds the library root (`BIFROST_ROOT`, else the selected rootfs profile, else a default
  rootfs next to the executable or in the user or system data folders) and prints `--rootfs-list`.
- `Loader/RootfsSetup.cpp`: `--binfmt`, which runs `binfmt.sh`, and `--setup-rootfs`, which runs the checkout's `install-rootfs.sh`, and the hint after a program with a missing library.
- `Loader/LibrarySearch.cpp`: which libraries a program needs and doesn't have.
- `Loader/GuestLibcSymbol.cpp`: finds symbols in the libc and `ld.so` that a guest `ld.so` mapped, for the thread flag
  and TLS of threads the emulator creates.

## Syscall families

`Syscalls/Syscalls.cpp` tries each family handler in turn; families own
disjoint syscall numbers, so order affects only lookup cost. Frequent calls, including raw clock reads and process
and thread identity queries, go straight to their family after the common signal, hook and tracing checks.

- `Files/`: `FileSystem.cpp` dispatches `Descriptors.cpp` (fd I/O, dup,
  fcntl, sync), `Paths.cpp` (open/mkdir/rename/link/chdir/mount), `Metadata.cpp`
  (stat, getdents, chmod/chown, utimensat) and `Transfer.cpp` (splice,
  sendfile); shared helpers are in `FilesInternal.hpp`. `EventIO.cpp` owns
  epoll/eventfd/timerfd/poll/inotify/signalfd, `Sockets.cpp` the socket calls
  and `Ioctl.cpp` ioctl.
- `Process/`: `Process.cpp` dispatches scheduling, identity, wait and exit;
  `Threads.cpp` (clone/futex) and `Signals.cpp` are separate families.
- `Memory.cpp`, `Time.cpp`, `Compatibility.cpp` (newer or rarely used calls).
- `HostCalls/`: Bifrost-private numbers from 0x1000 — API thunk dispatch and
  adapter export lookup (`Thunks.cpp`), the Android launcher window/input/audio
  ABI (`Android.cpp`) and dynamic-linker services (`DynamicLinker.cpp`).

## Guest code

Code under `Guest/` is compiled for, or runs inside, the guest:

- `Guest/Android/Include/`: freestanding Bionic and NativeActivity headers.
- `Guest/Android/Adapters/`: Bionic libraries that stand in for Android's own (EGL, OpenGL ES 1, Vulkan, surfaces,
  gralloc, AAudio, OpenSL ES, assets, log, the Activity window, the looper and the preloaded Java Binder attach), built by
  `Tools/Android/build-android-adapters.py`.
- `Guest/Android/Launchers/`: programs that start native apps, ART and the Zygote, the `am` command, and the helpers of the
  realm's media services.
- `Guest/Android/Managed/`: the Java side. `ManagedLauncher.java` starts an app, `ManagedZygote.java` forks its service
  processes, and `Framework/` holds the framework services that run inside the app. `Stubs/` has classes to compile
  against. Built by `Scripts/Android/android_managed.py build`.
- `Guest/Android/Probes/`: standalone framework probe classes.
- `Guest/VDSO/`: AArch64 vDSO source; its linked image is embedded as
  `Source/System/Loader/VdsoBytes.h`.

Subsystem `*Internal.hpp` headers are private implementation details. Keep a
protocol's callbacks and their file-local state together. Splits should follow
responsibilities, rather than an arbitrary maximum line count: a coherent
decoder or syscall dispatch table can reasonably remain large.

## Tools, tests and documentation

| Directory | Contents |
|---|---|
| `Scripts/Android/` | Launch, install, supervise and test Android applications; the desktop library (`android_launcher.py`) and its gamepad control (`android_gamepad.py`); `asgard setup` and what a tree still lacks or has out of date (`android_provisioning.py`); the warning when an installed Asgard and the emulator are different builds (`android_pairing.py`) |
| `Scripts/Testing/` | Guest suite, JIT verification and focused compatibility checks |
| `Scripts/Setup/` | Rootfs and runtime setup, fixture download orchestration, host package and tool detection (`install-deps.sh`, `find-host-tools.sh`) |
| `Scripts/Bench/` | Benchmark runner |
| `Tools/Android/` | Android provisioning and adapter builders |
| `Tools/AppImage/` | The installer AppImage and its build |
| `Tools/CodeGen/` | Table specifications, generators and consistency checks |
| `Tools/Fetch/` | Toolchain/header fetchers, and the SDL3 source build (`fetch-sdl3.py`) |
| `Tools/Reference/` | Independent instruction and reference implementation utilities |
| `Assets/Branding/` | The project icon (`bifrost-emu-icon.svg`; the library has its own, `Scripts/Android/asgard-icon.svg`) and the 1280×640 GitHub social preview card |
| `Tools/Site/` | The project site (home, install, games, screenshots, changelog and JIT pages, with a collapsible sidebar): `build-site.py` builds it from `Docs/Players/COMPATIBILITY.md`, `Docs/Development/PERFORMANCE.md`, `Docs/Players/SCREENSHOTS.md`, `compatibility.json` and the version into `layout.html` (sidebar) with `home.html`, `install.html`, `games.html`, `screenshots.html`, `changelog.html` and `jit.html` (`.github/workflows/pages.yml` deploys it) |
| `Tests/Unit/`, `Tests/Apps/`, `Tests/Asm/` | Guest fixtures, application probes and assembly tests |
| `Tests/Stress/` | Random call patterns that Linux and Bifrost must answer alike (`linux_stress.py`), in `Android/` random steps of an app's screens, files, sound and notifications (`android_stress.py`), and in `Graphics/` random OpenGL ES and Vulkan calls (`graphics_fuzz.py`) |
| `Tests/Host/` | Native host checks and Java framework probe sources |
| `External/frostjit/` | The CPU core (FrostJIT, interpreter, guest memory, `frost::CPU`) with its own build file, docs, guest fixtures and `frost-run` runner; see its `AGENTS.md` |
| `ThirdParty/` | Vendored headers, registries and dependencies |
| `Docs/Development/Android/`, `Docs/Apps/`, `Docs/archive/` | Android contracts, per-app notes, and dated history |

Downloaded toolchains and SDKs retain their own internal names, such as
`Tools/aarch64-linux-musl-cross/` and the Android NDK's `include/android/`.
Guest paths such as `/proc`, `/system` and `/data/local/tmp` also retain their
platform spelling. Repository renames must not rewrite those external paths.

The Makefile discovers `.cpp` files recursively under `Source/`. Objects and
dependency files mirror their paths inside each build configuration. A source
manifest triggers relinking after removals or renames; static archives are
created fresh and replaced after success so removed members cannot survive.
SDL/GL and headless builds retain separate directories under `build/`.
The CPU core in `External/frostjit/` has its own build rules in `frostjit.mk`, which the Makefile includes; it
can also build and test on its own (`make -C External/frostjit check`). Bifrost compiles the core's sources
into its own program, except `Source/FrostCPU/` (the standalone `frost::CPU`), which only `libfrostjit.a`
carries. `make core-include-check` compiles the core with only its own include folders.
Generated guest binaries, runtime state and downloaded dependencies are ignored.

## Validation after a move or split

Build both supported host configurations, run `make generated-check`, then run
the guest suite in JIT and interpreter modes. For compiler changes, also run
`make verify`. API, Android adapter and framework probe tests exercise paths
that an emulator-only build does not cover. Rebuild stale ignored guest fixtures
before treating their failures as runtime regressions. Graphics runs need GPU
and display access; audio-only stress tests may intentionally select dummy audio.

See [the test guide](TESTS.md), [Android runtime guide](Android/ANDROID_RUNTIME.md)
and [JIT guide](../../External/frostjit/Docs/JIT.md) for the exact contracts and current validation limits.
