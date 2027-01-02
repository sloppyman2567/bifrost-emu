# Asgard Binder transport

Bifrost provides virtual `/dev/binder`, `/dev/hwbinder` and `/dev/vndbinder`
character devices. By default each device has an independent context per emulator; no
request reaches the host Binder driver or the host's Android services.
Asgard's optional shared broker places these contexts in a separate OS process,
allowing independent guests to communicate. See
[shared process setup and tests](ANDROID_RUNTIME_REFERENCE.md#shared-guest-processes-october-11-2026).
The wire layout is AArch64 Binder protocol 8, checked against the
[Linux Binder UAPI](https://raw.githubusercontent.com/torvalds/linux/v6.12/include/uapi/linux/android/binder.h)
and [driver implementation](https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/android/binder.c).

## Supported operations

- Device discovery through stat/fstatat/statx and access/faccessat2.
- Version queries, maximum-thread configuration and per-thread extended errors.
- Exclusive context-manager registration, including its pointer/cookie form.
- Looper entry/exit, `BR_SPAWN_LOOPER` requests, registration accounting and
  maximum spawned-worker limits. User space creates the requested thread.
  The shared broker tracks up to 1,024 guest thread IDs per endpoint. A successful
  `BINDER_THREAD_EXIT` frees that thread's slot. If the thread still owes a synchronous reply, exit
  returns `EBUSY` and keeps the slot.
- Transactions to context handle 0 and service handles, synchronous replies and one-way
  delivery between guest endpoints, including independent emulator processes
  attached to an Asgard realm.
- One-way calls on each Binder object execute serially until the receiver
  releases the active transaction's buffer. Other objects and synchronous
  calls remain independently dispatchable. This includes context handle 0.
- Per-thread completion/reply queues, synchronous call stacks, and manager
  work delivered to registered loopers. A thread gets work of its process only while it neither serves a call nor waits for
  the answer to one (Linux's `binder_available_for_proc_work_ilocked`). Until 2027-01-02 a thread that handled a one-way call
  and waited for an answer got other work, and later answers went to the wrong calls: codecs mixed up their buffers, stopped,
  or ended the app.
- Blocking reads, nonblocking `EAGAIN`, guest-signal interruption with `EINTR`,
  and wakeups during process exit/emulator teardown.
- `BR_DEAD_REPLY` when an endpoint closes with unhandled synchronous work.
- A reply that can't be delivered fails the call that waits for it. The thread that replied gets `BR_TRANSACTION_COMPLETE`.
- Per-handle death subscriptions, `BR_DEAD_BINDER`, `BC_DEAD_BINDER_DONE` and
  `BR_CLEAR_DEATH_NOTIFICATION_DONE`. Clear-before-death, clear while queued or
  delivered, acknowledgement-before-clear, and already-dead subscriptions are
  tracked separately. Releasing the final handle reference removes its watch.
- Read-only receive arenas, buffer release, zeroing and free-range coalescing.
- Flat Binder object translation, forwarding of handles, restoration of local
  pointer/cookie pairs, and strong/weak reference commands with owner notifications.
- Flat descriptor transfer, `BC_TRANSACTION_SG`/`BC_REPLY_SG`, copied pointer
  buffers, ordered nested-parent fixups and FD arrays. FD-array descriptors are
  released with their receive buffer; flat descriptors remain open until closed
  by the recipient. All source objects are validated before reference commit.

## Concurrency and broker channels

Shared-Binder process leaders use their host PID as the guest PID/TID.
Worker allocation skips that ID, including native callback workers. Previously
a leader with PID 5 or 6 inside a PID namespace could collide with a synthetic
worker ID, corrupting ART startup. The Bionic bootstrap now creates 16 workers
and checks their TIDs against the leader. With a low-PID shared-broker run the
old binary exits 3; the fixed binary completes. Framework service probes also
pass through the shared broker in JIT and interpreter mode. This checks unique
identities within each guest process, not globally unique worker IDs across
independent guest processes.

The domain uses an ordinary mutex for shared handle/ownership/queue metadata.
Promoted peer references are retained until after unlocking, so a last-reference
release cannot recursively enter teardown while the lock is held. Transaction
command peers are released before a blocking read, so an acquire-and-read ioctl
cannot pin the dying owner whose death notification it is waiting for. Transaction
payload and scatter-buffer staging runs outside that lock. Wakeups target the
receiving endpoint, rather than every Binder thread in the domain. A read returns
at most one transaction, matching the Linux driver; delivering multiple calls in
one read previously stacked unrelated callers and misrouted replies under load.

Asgard RPC connections stay open across operations. Each Binder open pools up
to eight idle channels, while concurrent blocking calls borrow separate channels.
The separate lifetime connection still owns the endpoint and detects process
exit. Imported sender FDs are scoped to each RPC, preventing concurrent sends
from overwriting each other's captured files at a reused guest descriptor number.
Cancelled or broken channels are discarded. Wire protocol 2 carries explicit
FD patch widths and buffer lifetimes. The CLI detects protocol-1 brokers and
requires their app sessions to stop before a realm restart; it does not silently
replace a live older broker.

The broker mirrors each endpoint's guest memory in its own `Memory` window,
all in one host process, and accepts up to 128 endpoints. Every process
started with `--android-binder-broker` therefore runs with a 512 GiB guest
address space, and each mirror
has the same size. Mirrors sized like a standalone guest (64 TiB, halving
when refused) used up x86-64's 128 TiB user space after eight endpoints;
later opens were closed and the guest saw `ECONNREFUSED` from `/dev/binder`.
In Hungry Shark World this killed the Play Store process that answers the
age-signals check, so startup stalled. 512 GiB is the user address space of
Android 15's arm64
[GKI kernel](https://android.googlesource.com/kernel/common/+/refs/heads/android15-6.6/arch/arm64/configs/gki_defconfig):
4 KiB pages and no `CONFIG_ARM64_VA_BITS` override, so
[Kconfig](https://android.googlesource.com/kernel/common/+/refs/heads/android15-6.6/arch/arm64/Kconfig)
selects `ARM64_VA_BITS_39`. Apps already run within it on such devices.
`test_asgard.py` holds 32 endpoints at once.

Metadata updates and receive-arena allocation/copy still serialize within a
domain. The broker still uses one host worker per connected channel, bounded by
its connection limit. These changes remove per-operation connection/thread churn
and broad wakeups; they do not establish kernel-Binder throughput or eliminate
all lock contention.

Receive arenas use offset-zero `MAP_PRIVATE` with `PROT_READ`, up to 4 MiB.
Receive arenas reserve an unoccupied range below the direct-window boundary,
even after ART has installed high fixed mappings. The focused Binder fixture
checks this placement and verifies that a preceding high mapping survives.
The driver writes through a separate writable host alias of a private memfd;
CPU stores remain blocked by real read-only host page permissions. There is
no writable interval in the guest mapping. The memfd is never exposed as a
host fd to guest polling/ioctl passthrough.

Payloads are limited to 1 MiB, pending transaction bytes must fit the receive
arena's remaining capacity, transaction admission checks a 256-event queue budget and
synchronous stacks have a 64-call limit. Malformed command sizes, unknown
commands, invalid pointers and duplicate buffer releases fail explicitly.
Partial command progress is reported in `write_consumed`/`read_consumed`.
Unmapping any part of an arena invalidates it before guest address reuse;
active Binder arenas cannot gain write/execute permission or move via mremap.

## Realm services and process state

The broker's control channel now carries several operations:
- `OPEN` requires the reported guest PID to equal the socket's
  `SO_PEERCRED` PID.
- `STATUS` (7) returns the media JSON, or `disabled` when no verified codec
  runtime is attached.
- `ENABLE_MEDIA` (8) attaches an absolute root and a routing mask. The mask
  must be a subset of the broker's own probed `HostDecoder::routing_mask()`.
  This op declares the Codec2 `default` (only when the mask is nonzero) and
  `software` HALs and starts the realm-owned `CodecServices`. A second
  attach returns `EALREADY`.
- `PROCESS_STATE` (9) records the authenticated sender's lifecycle state:
  top 2, cached 10 or 19, with oom adjustments 0, 500 and 900. The managed
  launcher reports these through private op 14 on resume and pause.
- `STOP` stops and reaps the media children before it acknowledges.

Codec services, their logs and roots belong to the broker, so app exit
does not stop them. Ephemeral launcher brokers send a synchronous `STOP`
when they close.

`Services/ProcessInfo.cpp` serves the native `processinfo`
(`IProcessInfoService`) Parcel contract to ResourceManagerService. It
answers with tracked states and scores; unknown PIDs report state 20 and
adjustment -10000. Counts are bounded to 4096. Following API 35's
`platform.xml`, only root, system, media (1013) and cameraserver (1047) may
query OOM scores. The host service uses platform stability; with stability
0, Java `getService` failed. Only UID 1013 may register
`media.resource_manager`, only UID 1040 may register `media.extractor`, and only UID 1046 may register a Codec2
component store. Media decoding and Surface contracts are described in
[the runtime guide](ANDROID_RUNTIME_REFERENCE.md#host-media-decoding-2026-10-14).

`Services/PermissionController.cpp` serves `permission` (`IPermissionController`), which Android's native services ask about a
caller. libbinder waits for it without an end, and ResourceManagerService asks with its lock held, so without it no codec opened
anymore once a codec was cleaned up while another was created. Only `checkPermission` is there: root and system may do everything,
the media user what Android 15's `platform.xml` assigns to it, and nobody else anything. The broker doesn't know the manifest of an
app. Both services answer through `Services/HostCall.cpp`; use it for another small one.

## Boundaries

This is a transport foundation, not a complete Android Binder driver. It does
not yet implement transaction security contexts, Binder polling/epoll or process
freezing. A synchronous
transaction sent while serving one goes to the first thread on the served
call's sender chain that belongs to the target, as Linux's
[`binder_transaction`](https://github.com/torvalds/linux/blob/v6.12/drivers/android/binder.c)
walks `from`/`from_parent`; that waiting thread reads it from its own queue.
One-way transactions and calls from threads serving nothing go to the
process's loopers. Calls queued for a thread receive `BR_DEAD_REPLY` when it
exits or its endpoint closes. Sender chains are capped at 64 threads. Cross-process descriptor transfer requires
host-backed descriptors. Unsupported ioctls return `ENOTTY`; unsupported command
streams return `EINVAL`; transactions with unsupported objects receive
`BR_FAILED_REPLY` and an `ENOTSUP` extended error. Malformed object offsets return
an `EINVAL` extended error. Handle 0 is pinned while its manager endpoint is open.
Each endpoint is limited to 1,024 live objects, 1,024 live handles, 1,024 outstanding death records,
64 objects and 64 descriptors per parcel. As in Linux, a handle is freed with its last strong or weak
reference, and an object once no handle, unanswered `BR_INCREFS`/`BR_ACQUIRE` or one-way call refers
to it, so the limits count only what is still in use. The owner is asked to drop a reference
(`BR_RELEASE`, `BR_DECREFS`) only after it has answered the `BR_INCREFS`/`BR_ACQUIRE` before it. The 1 MiB transaction budget includes
aligned data, offsets and scatter buffers. The first transaction an endpoint refuses for one of these
limits prints a `[binder] limits:` line; `BIFROST_BINDER_TRACE=1` prints one for every refusal.

The opt-in service-manager subset below supports named native endpoints. Full
Android servicemanager/framework compatibility remains incomplete. The separate
[SpongeBob Activity creation probe](../../archive/ANDROID_RUNTIME-history.md#installed-app-creation-checkpoint-2026-10-07)
passes through `onCreate`; it does not exercise playable window attachment.

## Native service-manager subset

`--android-services` reserves handle 0 on `/dev/binder` for a host-owned registry.
Without this flag, the existing guest context-manager contract is unchanged.
`/dev/hwbinder` and `/dev/vndbinder` retain independent raw contexts. Select
the mode before opening a Binder endpoint; an explicit guest context-manager
registration is rejected while the host manager is selected.

A transaction's sender UID is the Android identity under `--android-runtime` and 0 without it, whatever the host
account is: host UID 1000 would otherwise be Android's privileged system UID. It is taken when the device is opened, so
an `--android-zygote` child that has dropped to its app UID opens Binder as that UID; the uid-0 Zygote itself is refused
(`EPERM`), so the broker never sees a root sender.
The Android property area reports `servicemanager.ready=true` in this mode and
`false` without it, so native libbinder can contact the selected registry.

The wire subset follows the pinned image's
[IServiceManager AIDL](https://github.com/LineageOS/android_frameworks_native/blob/lineage-22.2/libs/binder/aidl/android/os/IServiceManager.aidl)
(LineageOS 22.2, which inserts `getService2` at code 2, so every later method is one higher than in Android 15 r1)
and [Parcel interface header](https://android.googlesource.com/platform/frameworks/native/+/android-15.0.0_r1/libs/binder/Parcel.cpp):
StrictMode, WorkSource, `SYST` and the String16 interface descriptor.
It implements interface discovery, `getService`, `getService2`, `checkService`, `addService`,
dump-priority-filtered `listServices`, `isDeclared`, `getDeclaredInstances` and `updatableViaApex` (always null), with
bounded ASCII names and aligned
parcels. `getService2` and `checkService` return the `Service` union (tag `serviceWithMetadata`, then the
`ServiceWithMetadata` parcelable with `isLazyService` false), as libbinder's `Service::writeToParcel` writes it. The codes
are the image's: an image with a different `IServiceManager` needs the table in `Services.cpp` changed with it. Lookups are nonblocking. `PING_TRANSACTION` returns status 0, as
libbinder's first use of handle 0 requires. Unknown transaction codes return
Android's `UNKNOWN_TRANSACTION` status; malformed parcels fail explicitly.
Transactions accept Java's `FLAG_COLLECT_NOTED_APP_OPS` (2) and `TF_ACCEPT_FDS`
(0x10); neither makes a call one-way. `BIFROST_BINDER_TRACE=1` logs
transactions, registry calls and failure replies.

The virtual HAL manifest declares
`android.hardware.graphics.allocator.IAllocator/default`. Its V2 implementation
is owned by the Binder domain, including in the shared broker, and is available
without a Java publisher. App registration cannot replace that instance. Host
service handles retain normal strong/weak, transfer and death-subscription
bookkeeping, but an app disconnect does not kill a realm-owned object. The
allocator validates bounded descriptors/counts and transfers sealed-size memfds
using the same fd delivery path as guest Binder replies. See the
[Gralloc5 contract and validation](ANDROID_RUNTIME_REFERENCE.md#software-gralloc5-2026-10-13).

The registry holds strong references to real guest Binder objects. Lookup
returns callable translated handles, whose receive-buffer references follow
the existing acquire/free/release rules. Owner teardown removes its services.
A name another owner registers again is replaced while that owner lives, as
before, but the registration it replaced is kept (up to 8 per name) and takes
the name back when the replacing owner goes away. Sessions sharing a realm each
publish the device services (`SurfaceFlingerAIDL`, `sensorservice`, the audio
services); without this, a short-lived Play services window session removed the
app's own on exit, and processes the app started afterwards could not create a
`DisplayEventReceiver` (`status=-19`) or reach `SurfaceFlinger`. An owner
re-registering its own name still replaces its entry without stacking.
Limits are 256 registered services, 127-byte names and the existing per-endpoint
handle, queue and receive-arena budgets. No placeholder framework services
are registered. Notifications, lazy services, declarations, permission policy
and complete platform servicemanager behavior are outside this subset.

The package launcher enables this mode automatically; see
[signed native APK launch](ANDROID_APK_REFERENCE.md#launch-paths).

## Syscall options

`prctl` now retains validated dumpability and THP-disable state, irreversible
per-thread no-new-privileges state, and per-thread timer slack. New threads
inherit their parent's no-new-privileges and timer slack; resetting slack to
zero restores the child's inherited default. THP disabling is recorded; Bifrost
does not independently allocate guest transparent huge pages. These controls
operate inside the guest model rather than changing the host process's security
policy. Other pre-existing compatibility stubs remain outside this change.

`membarrier` uses the host kernel's cross-thread barrier, supports available
GLOBAL/PRIVATE_EXPEDITED/SYNC_CORE commands, records guest registration state,
and reports a filtered support mask. RSEQ barriers and CPU-targeted requests
are not advertised. A local atomic fence is insufficient for this operation.

`PR_SET/GET_TAGGED_ADDR_CTRL` remain unsupported (`EINVAL`) under
`--android-runtime`. Existing Android CPU data-TBI support does not establish the
full tagged-syscall ABI or MTE semantics, and success would make Bionic tag every
heap pointer. Linux programs get the two options
([Pointer tags and page sizes](ANDROID_RUNTIME_REFERENCE.md#pointer-tags-and-page-sizes)).

## Verification

```bash
make -j6
make cross SRC=Tests/Unit/android_binder.c OUT=Tests/Unit/android_binder.elf
make cross SRC=Tests/Unit/android_binder_objects.c OUT=Tests/Unit/android_binder_objects.elf
make cross SRC=Tests/Unit/android_binder_features.c OUT=Tests/Unit/android_binder_features.elf
make cross SRC=Tests/Unit/android_binder_exit.c OUT=Tests/Unit/android_binder_exit.elf
make cross SRC=Tests/Unit/android_syscall_options.c OUT=Tests/Unit/android_syscall_options.elf
make cross SRC=Tests/Unit/android_service_manager.c OUT=Tests/Unit/android_service_manager.elf
bash Scripts/Testing/run_tests.sh --filter 'android_binder|android_syscall_options'
bash Scripts/Testing/run_tests.sh --no-jit --filter 'android_binder|android_syscall_options'
bash Scripts/Testing/run_tests.sh --filter android_service_manager
bash Scripts/Testing/run_tests.sh --no-jit --filter android_service_manager
bash Scripts/Android/test_android_bionic.sh
python3 Scripts/Android/test_asgard.py
```

The October 11 feature fixture exercises nested pointer copying/rebasing,
SG requests and replies, ordered-fixup rejection, insufficient scatter space,
bad FDs, FD-array buffer cleanup, death clear/ack order, duplicate watches,
already-dead objects, released watches, context-manager death, owner teardown
while an acquire-and-read ioctl waits for death, looper requests,
unsolicited/duplicate registration, thread exit and a zero worker limit. It runs
locally under both engines and through the broker with real Bionic.

The `lifetime` case in `android_binder_process.c` keeps one endpoint open while
1,100 Bionic workers take turns querying the version and issuing `BINDER_THREAD_EXIT`.
`test_asgard.py` runs it under both engines. This checks slot reuse, not 1,100
simultaneous workers or threads that disappear without the ioctl.

The `interrupted` case signals a thread that joined the pool and waits. The call has to end with `EINTR` and `write_consumed` at the
commands it did, since libbinder asks again with the rest. So a client that gets a signal closes its sending side only and still
takes the broker's answer; until 2026-12-31 it hung up, and the thread joined the pool twice (`EINVAL`, which ends the app).

The objects fixture publishes and releases 1,100 objects one at a time, more than
either table holds. `test_asgard.py` also exercises 1,000 ioctls on one persistent stream, all four
JIT/interpreter combinations of independent server/client processes with nested
SG buffers and descriptors, killed-server death recipients in both engines,
and eight concurrent clients completing 1,600 checked request/reply calls.
The observed stress duration is a local test measurement, not a comparison to
kernel Binder. `android_binder_features` checks one nested synchronous
callback reaching a waiting non-looper thread, a one-way callback that
does not, and a pool thread that gets its answer before other work; deeper cross-process chains, Binder epoll integration and a
Chromium renderer process are not covered.

The Binder fixture checks 61 behaviors including data round-trip, reply routing,
read-only protection, malformed requests, isolated device contexts, peer close,
invalidated receive mappings, blocking delivery and signal interruption. Mapping hooks track only virtual mapping devices;
ordinary Linux mmap/protection calls avoid scanning the file table. The
object fixture checks 43 behaviors including publishing a service, forwarding its handle, invoking it,
returning it to its owner, reference notifications and malformed parcels. The
exit fixture verifies that `exit_group` can terminate a thread blocked in a
Binder ioctl. The syscall fixture checks 22 state, inheritance, validation and
barrier behaviors on a host supporting the expedited commands. The pinned real
Bionic fixture also opens/maps Binder and checks `prctl` through actual Bionic
wrappers, in fixed/random ASLR and interpreter/JIT configurations.

The service-manager fixture checks 145 behaviors, including descriptor/name
validation, registration, lookup, a real invocation through the discovered
handle, reference ownership, priority filtering and service-owner teardown.
It also looks up `processinfo` and checks both methods' Parcel replies
(tracked and unknown PIDs, oom scores and a mismatched output length), and `permission` with its answers for root, system, media and an app.
It also runs inside the signed APK through the real Bionic wrappers. These
are subset tests; they do not prove compatibility with guest libbinder or the
Android framework as a whole.

At the latest October 5 checkpoint, the complete Linux suites pass 273/273 in JIT
mode and 266/266 in interpreter mode (seven JIT-only tests skipped). These
runs include the mapping registry, device discovery, object transfer and
XWayland/JIT regressions. The separate real Bionic bootstrap passes its six
fixed/random ASLR and execution-mode configurations.
