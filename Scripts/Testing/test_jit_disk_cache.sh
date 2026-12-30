#!/usr/bin/env bash
# Persistent JIT cache (BIFROST_JIT_DISK_CACHE): a run records translations,
# later runs at other ASLR bases reuse them with the same results, verify
# mode finds every reused record equal to a fresh compile, reused blocks that
# get hot are compiled again with Carry, damaged files and
# a small budget degrade to compiling, concurrent writers are merged, the
# same file-backed code mapped below and above 4 GiB records the same bytes
# (verify finds no mismatch, the other address reuses it), a
# codegen switch selects another fingerprint, a new build prunes older ones
# without dropping what it records, a cache directory that others can
# write to keeps the cache off, reused code is about as small as compiled
# code, and records without page checks stay out where they are needed.
set -Eeuo pipefail  # E: the ERR trap below holds in functions too
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=${BIFROST_EMU:-$repo/bifrost-emu}
fixture="$repo/External/frostjit/Tests/Unit/jit_dispatch_cache_growth.elf"
if [[ "$emu" != /* ]]; then emu="$PWD/$emu"; fi
relocated="$repo/External/frostjit/Tests/Unit/jit_disk_cache_relocated.elf"
countdown="$repo/External/frostjit/Tests/Unit/jit_countdown.elf"
order="$repo/External/frostjit/Tests/Unit/jit_disk_cache_order.elf"
userfault="$repo/Tests/Unit/test_userfaultfd.elf"
for f in "$fixture" "$relocated" "$countdown" "$order" "$userfault"; do
    if [[ ! -f "$f" ]]; then echo "Missing $(basename "$f"); build with make setup-tests" >&2; exit 1; fi
    if [[ "${f%.elf}.c" -nt "$f" ]]; then echo "Stale $(basename "$f"); rebuild with make setup-tests" >&2; exit 1; fi
done
# Record everything before exiting; normally a short program leaves some of it to its next run.
export BIFROST_JIT_DISK_CACHE_DRAIN=1
work=$(mktemp -d /tmp/bifrost-disk-cache-test.XXXXXX)
trap 'rm -rf -- "$work"' EXIT
trap 'echo "stopped at line $LINENO: $BASH_COMMAND" >&2' ERR  # most output goes to logs that are deleted

# What the budget limits: file bytes (du would add filesystem-specific directory sizes).
file_bytes() { find "$1" -type f -printf '%s\n' | awk '{s += $1} END {print s + 0}'; }
run() {  # run LOG [ENV...]: the fixture with the cache in $work/cache
    local log=$1; shift
    env -u BIFROST_ROOT -u BIFROST_JIT_CACHE_APP BIFROST_JIT_DISK_CACHE=1 BIFROST_JIT_DISK_CACHE_DIR="$work/cache" \
        BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=0 "$@" timeout -s KILL 60 "$emu" --verbose "$fixture" > "$work/$log.log" 2>&1
}
# A normal launch emits no per-block counters; --verbose does. A
# verification pass with counters must select a different fingerprint.
unset BIFROST_STATS_PERIOD
env -u BIFROST_ROOT -u BIFROST_JIT_CACHE_APP BIFROST_JIT_DISK_CACHE=1 \
    BIFROST_JIT_DISK_CACHE_DIR="$work/counters" timeout -s KILL 60 "$emu" "$fixture" > "$work/plain.log" 2>&1
run counters BIFROST_JIT_DISK_CACHE_DIR="$work/counters" BIFROST_JIT_DISK_CACHE=verify
run record
run reuse
run verify BIFROST_JIT_DISK_CACHE=verify
# The same blocks compiled and reused, without Carry translations of the hot ones in between.
run size_compiled BIFROST_JIT_DISK_CACHE_DIR="$work/size" BIFROST_CARRY=0
run size_reused BIFROST_JIT_DISK_CACHE_DIR="$work/size" BIFROST_CARRY=0
# Records made where the host covers missing pages have no page checks. A host that refuses userfaultfd (here through a
# seccomp filter) needs them, so those records must not be used.
refused=(python3 -c '
import ctypes,os,struct,sys
libc=ctypes.CDLL(None,use_errno=True)
code=[(0x20,0,0,0),(0x15,0,1,323),(0x06,0,0,0x00050001),(0x06,0,0,0x7fff0000)]  # x86-64 userfaultfd: EPERM
raw=ctypes.create_string_buffer(b"".join(struct.pack("HBBI",*i) for i in code))
class Prog(ctypes.Structure): _fields_=[("n",ctypes.c_ushort),("p",ctypes.c_void_p)]
prog=Prog(len(code),ctypes.addressof(raw))
assert libc.prctl(38,1,0,0,0)==0 and libc.prctl(22,2,ctypes.byref(prog),0,0)==0
os.execv(sys.argv[1],sys.argv[1:])')
for phase in covered refused; do
    launcher=(); [[ $phase == covered ]] || launcher=("${refused[@]}")
    env -u BIFROST_ROOT -u BIFROST_JIT_CACHE_APP BIFROST_JIT_DISK_CACHE=1 BIFROST_JIT_DISK_CACHE_DIR="$work/userfault" \
        timeout -s KILL 60 "${launcher[@]}" "$emu" --verbose "$userfault" > "$work/userfault-$phase.log" 2>&1
done
# Records are read, not mapped: a process using main.bin keeps only (part of) its index resident.
run resident
# A stable set near the budget should lose only a small tail on merge,
# not an entire quarter. Size the budget from this build's actual index.
main_bytes=$(stat -c %s "$work"/cache/*/*/main.bin)
fit_kb=$(( (main_bytes + 1023) / 1024 ))
run fit_record BIFROST_JIT_DISK_CACHE_DIR="$work/fit" BIFROST_JIT_DISK_CACHE_KB=$fit_kb
run fit_merge BIFROST_JIT_DISK_CACHE_DIR="$work/fit" BIFROST_JIT_DISK_CACHE_KB=$fit_kb
fit_bytes=$(stat -c %s "$work"/fit/*/*/main.bin)
(( fit_bytes > main_bytes * 85 / 100 && fit_bytes <= fit_kb * 1024 ))
# main.bin's index saves a pread but its lengths are only hints. Check an
# independent CRC32C and reject a stale format or inconsistent lengths.
python3 - "$work" <<'PY_CACHE'
import pathlib, struct, sys
root=pathlib.Path(sys.argv[1])
main=next((root/'cache').glob('*/*/main.bin'))
data=bytearray(main.read_bytes())
assert struct.unpack_from('<I',data,4)[0]==8
offset,count=struct.unpack_from('<QQ',data,32)
assert count>1000 and offset+count*24==len(data)
_,start,size,_=struct.unpack_from('<QQII',data,offset)
assert size==struct.unpack_from('<I',data,start+4)[0]
record=data[start:start+size]
expected=struct.unpack_from('<I',record,24)[0]
record[24:28]=bytes(4)
crc=0xffffffff
for b in record:
    crc ^= b
    for _ in range(8):
        crc=(crc>>1)^(0x82f63b78 if crc&1 else 0)
assert expected==crc^0xffffffff
for name in ('stale','length'):
    path=root/name/main.relative_to(root/'cache')
    path.parent.mkdir(parents=True,mode=0o700)
    changed=data.copy()
    if name=='stale': struct.pack_into('<I',changed,4,7)
    else:
        for at in range(offset,len(data),24):
            size=struct.unpack_from('<I',data,at+16)[0]
            struct.pack_into('<I',changed,at+16,size-8)
    path.write_bytes(changed)
PY_CACHE
run stale BIFROST_JIT_DISK_CACHE_DIR="$work/stale"
run length BIFROST_JIT_DISK_CACHE_DIR="$work/length"
# A segment ends with an index of its records. Without a usable one (its process died while writing) it is read instead.
run segment BIFROST_JIT_DISK_CACHE_DIR="$work/segment" BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=60
python3 - "$work/segment" <<'PY'
import pathlib,sys
found=list(pathlib.Path(sys.argv[1]).glob('*/*/seg-*.bin'))
assert len(found)==1,found
data=found[0].read_bytes()
assert data[-8:-4]==b'BJX1',data[-24:]
found[0].write_bytes(data[:-8]+b'\0'*8)
PY
run no_index BIFROST_JIT_DISK_CACHE_DIR="$work/segment" BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=60
# Damage: flip bytes inside main.bin's records and cut a segment short.
python3 - "$work/cache" <<'PY'
import pathlib,sys
root=pathlib.Path(sys.argv[1])
main=next(root.glob('*/*/main.bin'),None)
assert main,'compaction wrote no main.bin'
data=bytearray(main.read_bytes())
for at in range(4096,len(data)//2,8192): data[at]^=0x5a
main.write_bytes(data)
for seg in root.glob('*/*/seg-*.bin'):
    seg.write_bytes(seg.read_bytes()[:max(48,seg.stat().st_size//2+3)])
PY
run damaged
rm -rf "$work/cache"
# Half of what the fixture records, whatever size the code generator makes it.
run budget BIFROST_JIT_DISK_CACHE_KB=512
budget_bytes=$(file_bytes "$work/cache")
rm -rf "$work/cache"
run writer1 & run writer2 & wait
run merged
run other_switch BIFROST_NO_FMA3=1
run third_switch BIFROST_NO_AVX2=1
# A fourth build: opening prunes the older fingerprints, oldest first, until the application is at three quarters of its
# budget, and what the build records must fit in the rest. A budget a tenth above what the three older builds use prunes
# one of them and leaves room for the new one. (The directories differ in size by about 10%, and which one sorts first changes
# with every build, so the budget comes from their total and not from any one of them.)
old_bytes=$(file_bytes "$work/cache")
prune_kb=$(( old_bytes * 11 / 10 / 1024 ))
run pruned BIFROST_NO_SELFLOOP=1 BIFROST_JIT_DISK_CACHE_KB=$prune_kb
fingerprints_after_prune=$(ls -d "$work"/cache/*/* | wc -l)
pruned_bytes=$(file_bytes "$work/cache")
# Every start cleans up after all applications. Copies of one recording stand for other applications; "other" ones carry
# another build in their file header.
rm -rf "$work/cache"
run stock
stock=$(dirname "$(ls "$work"/cache/*/*/seg-*.bin | head -n 1)")
store() {  # store DIR APP AGE_IN_DAYS [other]
    local to="$1/$2/$(printf '%s' "$2" | md5sum | cut -c1-32)"
    mkdir -p -m 0700 "$to"
    cp "$stock"/seg-*.bin "$to/"
    if [[ ${4:-} == other ]]; then
        for f in "$to"/seg-*.bin; do printf '\1\2\3\4' | dd of="$f" bs=1 seek=28 conv=notrunc status=none; done
    fi
    touch -d "$3 days ago" "$to"
}
left() { (cd "$1" && ls -d -- */ | tr -d '/' | sed '/^jit_dispatch/d' | sort | tr '\n' ' '); }
aged="$work/aged"
store "$aged" other-old 8 other
store "$aged" other-new 6 other
store "$aged" same-old 30
store "$aged" foreign 30 other
touch "$(ls -d "$aged"/foreign/*)/photo.jpg"
touch -d '30 days ago' "$aged"/foreign/*
mkdir "$aged/not-a-cache"; echo keep > "$aged/not-a-cache/file"
run aged BIFROST_JIT_DISK_CACHE_DIR="$aged"
aged_left=$(left "$aged")
# The limit: the longest unused go first, but not one that a process has open, here the oldest of all.
full="$work/full"
mkdir -m 0700 "$full"
env -u BIFROST_ROOT BIFROST_JIT_CACHE_APP=playing BIFROST_JIT_DISK_CACHE=1 BIFROST_JIT_DISK_CACHE_DIR="$full" \
    timeout -s KILL 60 "$emu" "$repo/Tests/Apps/toybox" sleep 50 > "$work/playing.log" 2>&1 &
playing=$!
for _ in $(seq 400); do if ls "$full"/playing/*/seg-*.bin >/dev/null 2>&1; then break; fi; sleep 0.05; done
touch -d '9 days ago' "$full"/playing/*
store "$full" app-a 3
store "$full" app-b 2
store "$full" app-c 1
one_kb=$(( $(file_bytes "$full/app-a") / 1024 + 1 ))
full_kb=$(( one_kb * 4 ))
run full BIFROST_JIT_DISK_CACHE_DIR="$full" BIFROST_JIT_DISK_CACHE_TOTAL_KB=$full_kb BIFROST_JIT_DISK_CACHE_KB=$(( one_kb * 2 ))
full_left=$(left "$full")
full_bytes=$(file_bytes "$full")
kill "$(pgrep -P "$playing" | head -n 1)" 2>/dev/null || true
wait "$playing" 2>/dev/null || true
# Its cache is free now. Only opening one counts as use, not what was recorded when. Two recordings of one program differ by
# about 1%, so whether app-b fits as well is chance; app-c always does.
run unused BIFROST_JIT_DISK_CACHE_DIR="$full" BIFROST_JIT_DISK_CACHE_TOTAL_KB=$(( one_kb * 3 )) BIFROST_JIT_DISK_CACHE_KB=$one_kb
unused_left=$(left "$full")
# The limit people set: 8 GiB without a setting, a config file's number, and 64 GiB at most. The stored files are sparse.
totals=""
total_case() {  # total_case NAME GB_OF_EACH [ENV...]: which of three applications stay
    local dir="$work/total-$1" name=$1 gb=$2; shift 2
    mkdir -m 0700 "$dir"
    for app in 1 2 3; do
        store "$dir" "app-$app" 0
        truncate -s "${gb}G" "$(ls "$dir/app-$app"/*/seg-*.bin | head -n 1)"
        touch -d "$(( 5 - app )) days ago" "$dir/app-$app"/*
    done
    run "total_$name" BIFROST_JIT_DISK_CACHE_DIR="$dir" "$@"
    totals+="$name:$(left "$dir" | tr -d ' ')"$'\n'
}
printf '[jit]\ndisk_cache_total = "4 GiB"\n' > "$work/total.toml"
total_case default 3
total_case config 3 BIFROST_CONFIG="$work/total.toml"
total_case env 3 BIFROST_CONFIG="$work/total.toml" BIFROST_JIT_DISK_CACHE_TOTAL_KB=67108864
total_case most 25 BIFROST_JIT_DISK_CACHE_TOTAL_KB=999999999
[[ $totals == $'default:app-2app-3\nconfig:app-3\nenv:app-1app-2app-3\nmost:app-2app-3\n' ]] ||
    { echo "jit_disk_cache: FAIL the limit for all applications: $totals"; exit 1; }
relocated_run() {  # relocated_run LOG ADDRESS [ENV...]: the code page mapped at ADDRESS
    local log=$1 address=$2; shift 2
    env -u BIFROST_ROOT -u BIFROST_JIT_CACHE_APP BIFROST_JIT_DISK_CACHE_DIR="$work/relocated-cache" \
        BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=0 "$@" timeout -s KILL 60 "$emu" --verbose "$relocated" "$address" \
        "$work/kernel.bin" > "$work/$log.log" 2>&1
}
relocated_run relocated_low 0x10000000 BIFROST_JIT_DISK_CACHE=verify
relocated_run relocated_high 0x7000000000 BIFROST_JIT_DISK_CACHE=verify
relocated_run relocated_reuse 0x7000000000 BIFROST_JIT_DISK_CACHE=1
# Same threaded loop at placements whose low 32 bits differ. Loops are not recorded; the code around them is.
for step in low high replay; do
    address=0x10000000
    mode=verify
    if [[ $step != low ]]; then address=0x7000000000; fi
    if [[ $step == replay ]]; then mode=1; fi
    env -u BIFROST_ROOT -u BIFROST_JIT_CACHE_APP BIFROST_JIT_DISK_CACHE_DIR="$work/relocated-mt-cache" \
        BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=0 BIFROST_JIT_DISK_CACHE="$mode" \
        timeout -s KILL 60 "$emu" --verbose "$relocated" "$address" "$work/kernel-mt.bin" mt \
        > "$work/relocated-mt-$step.log" 2>&1
done
# The first fault sees incoming flags. Later trips see the preceding SUBS.
for phase in record replay verify; do
    mode=1
    if [[ $phase == verify ]]; then mode=verify; fi
    env -u BIFROST_ROOT -u BIFROST_JIT_CACHE_APP BIFROST_JIT_DISK_CACHE_DIR="$work/countdown-cache" \
        BIFROST_JIT_DISK_CACHE="$mode" timeout -s KILL 15 "$emu" --verbose "$countdown" fault \
        > "$work/countdown-$phase.log" 2>&1
done
# Blocks loaded in groups, in the order they were recorded in: with one thread and with four, with code that changes and a file
# that shrinks under what is loaded early.
for how in record order skip rewrite cut threads-record threads; do
    env -u BIFROST_ROOT -u BIFROST_JIT_CACHE_APP BIFROST_JIT_DISK_CACHE_DIR="$work/order-cache" BIFROST_JIT_DISK_CACHE=1 \
        timeout -s KILL 30 "$emu" --verbose "$order" "$work/order.bin" "$(sed 's/^record$/order/; s/-record$//' <<< "$how")" \
        > "$work/order-$how.log" 2>&1
done
mkdir -m 0775 "$work/shared"
env -u BIFROST_ROOT BIFROST_JIT_DISK_CACHE=1 BIFROST_JIT_DISK_CACHE_DIR="$work/shared" \
    timeout -s KILL 60 "$emu" --verbose "$fixture" > "$work/shared.log" 2>&1
python3 - "$work" "$budget_bytes" "$fingerprints_after_prune" "$pruned_bytes" "$prune_kb" \
    "$aged_left" "$full_left" "$full_bytes" "$full_kb" "$unused_left" <<'PY'
import pathlib,re,struct,sys
work=pathlib.Path(sys.argv[1])
def stats(name,passed='jit_dispatch_cache_growth: ALL PASS'):
    log=(work/f'{name}.log').read_text()
    assert passed in log,(name,log[-3000:])
    line=re.findall(r'\[JIT\] disk cache: (.*)',log)
    assert line,(name,'no disk cache statistics',log[-2000:])
    return {k:int(v) for k,v in re.findall(r'(\w+)=(\d+)',line[-1])}
assert "jit_dispatch_cache_growth: ALL PASS" in (work/'plain.log').read_text()
assert len([p for p in (work/'counters').glob('*/*') if p.is_dir()]) == 2
counter=stats('counters')
assert counter['hits']==counter['verify_mismatches']==0 and counter['recorded']>1000,counter
print("guest instruction counters: plain and verbose records stay separate")
record,reuse,verify=stats('record'),stats('reuse'),stats('verify')
assert record['typed']>0 and verify['typed']>0 and verify['typed_mismatches']==0,(record,verify)
print(f"one emission: {record['typed']} records; {verify['typed']} checked against independent shifted compiles")
assert record['recorded']>1000 and record['hits']==0,record
assert reuse['hits']>0.9*(reuse['hits']+reuse['misses']),reuse
assert verify['verify_mismatches']==0 and verify['hits']>1000,verify
print(f"record {record['recorded']}, reuse {reuse['hits']} hits / {reuse['misses']} misses, verify {verify['hits']} equal")
hot=re.findall(r'carry when hot: Lean blocks counted=(\d+), given Carry=(\d+)',(work/'reuse.log').read_text())
assert hot and int(hot[-1][0])>0.9*reuse['hits'] and int(hot[-1][1])>0,(hot,reuse)
print(f"reused blocks: {hot[-1][0]} count their entries, {hot[-1][1]} got hot and were compiled again")
no_index=stats('no_index')
assert no_index['hits']>0.9*(no_index['hits']+no_index['misses']),no_index
print(f"segment without its index: {no_index['hits']} hits")
def files(name):
    found=re.findall(r'\[JIT\] disk cache files: mapped=([\d.]+) MiB resident=([\d.]+) MiB',(work/f'{name}.log').read_text())
    assert found,(name,'no mapped-file statistics')
    return float(found[-1][0]),float(found[-1][1])
used=stats('resident')
mapped,resident=files('resident')
assert used['indexed']>1000 and used['hits']>0.9*(used['hits']+used['misses']),used  # indexed: main.bin's records
# The index, the header and the pages the kernel maps around them: up to 0.2 MiB whatever the file's size.
assert mapped>0.5 and resident<0.5*mapped,(mapped,resident)
print(f"records read, not mapped: {used['hits']} hits from main.bin, {resident:.2f} of its {mapped:.1f} MiB resident")
for name in ('stale','length'):
    lost=stats(name)
    assert not lost['hits'] and lost['misses']>1000 and lost['recorded']>1000,lost
print('CRC32C matches independent reference; stale format and bad length hints fell back to compilation')
damaged=stats('damaged')
assert damaged['rejected']+damaged['misses']>0,damaged
print(f"damaged files: {damaged['rejected']} rejected, {damaged['hits']} reused, results correct")
budget=stats('budget')
assert budget['over_budget']>0 and int(sys.argv[2])<=512<<10,(budget,sys.argv[2])
print(f"512 KiB budget: {budget['recorded']} recorded, {budget['over_budget']} dropped, {sys.argv[2]} bytes on disk")
w1,w2,merged=stats('writer1'),stats('writer2'),stats('merged')
assert w1['recorded']>1000 and w2['recorded']>1000 and merged['hits']>0.9*(merged['hits']+merged['misses']),(w1,w2,merged)
print(f"concurrent writers: {w1['recorded']}+{w2['recorded']} recorded, next run {merged['hits']} hits")
other=stats('other_switch')
assert other['hits']==0 and other['recorded']>1000,other
print('codegen switch change: separate fingerprint, no reuse')
pruned=stats('pruned')
assert pruned['over_budget']==0 and pruned['recorded']>1000,pruned
assert int(sys.argv[3])<4 and int(sys.argv[4])<=int(sys.argv[5])<<10,sys.argv[3:]
print(f"new build: older fingerprints pruned to {sys.argv[3]} directories, {pruned['recorded']} recorded, none dropped")
aged_left,full_left,unused_left=(sys.argv[i].split() for i in (6,7,10))
assert aged_left==['foreign','not-a-cache','other-new','same-old'],aged_left
assert 'playing' in full_left and 'app-a' not in full_left and 'app-c' in full_left,full_left
assert stats('full')['recorded']>1000 and int(sys.argv[8])<=int(sys.argv[9])<<10,sys.argv[8:10]
assert 'playing' not in unused_left and 'app-c' in unused_left,unused_left
print(f"cleanup: other builds go after a week, {int(sys.argv[8])>>10} of {sys.argv[9]} KiB used by all, one in use and strangers' files kept")
moved=lambda name: stats(name,'jit_disk_cache_relocated: ALL PASS')
low,high,again=moved('relocated_low'),moved('relocated_high'),moved('relocated_reuse')
assert low['typed']>0 and high['typed']>0 and low['typed_mismatches']==high['typed_mismatches']==0,(low,high)
assert low['recorded']>100 and high['verify_mismatches']==0 and high['hits']>100,(low,high)
assert 'differs from a fresh compile' not in (work/'relocated_high.log').read_text()
assert again['hits']>100 and again['hits']>0.9*(again['hits']+again['misses']),again  # loops are not recorded
print(f"code moved from 0x10000000 to 0x7000000000: {high['hits']} records equal to fresh compiles, {again['hits']} reused")
mt_low,mt_proof,mt_reused=map(moved,('relocated-mt-low','relocated-mt-high','relocated-mt-replay'))
assert mt_low['recorded'] and mt_proof['hits'] and mt_reused['hits'], (mt_low,mt_proof,mt_reused)
assert mt_proof['typed_mismatches']==mt_proof['verify_mismatches']==0,mt_proof
print('multithreaded code: records reused at another address, equal to fresh compiles')
first,second,proof=(stats('countdown-'+phase,'jit_countdown: fault frames PASS')
                    for phase in ('record','replay','verify'))
assert first['recorded']>0 and second['hits']>0 and proof['hits']>0,(first,second,proof)
assert proof['typed_mismatches']==proof['verify_mismatches']==0,proof
print('pinned countdown: both load sites, first and later signal frames correct')
ahead={how:stats('order-'+how,'jit_disk_cache_order: ALL PASS') for how in ('record','order','skip','rewrite','cut','threads')}
assert ahead['record']['recorded']>400 and not ahead['record']['ahead'],ahead['record']
for how in ('order','threads'):
    assert ahead[how]['ahead']>300 and ahead[how]['hits']>0.9*(ahead[how]['hits']+ahead[how]['misses']),(how,ahead[how])
assert ahead['rewrite']['ahead']>100 and ahead['cut']['ahead']>50,(ahead['rewrite'],ahead['cut'])
print(f"groups: {ahead['order']['ahead']} of {ahead['order']['hits']} blocks loaded before they were asked for, "
      f"{ahead['threads']['ahead']} of {ahead['threads']['hits']} with four threads; changed code and a shortened file are safe")
compiled,reused=(float(re.search(r'bytes_per_instr=([0-9.]+)',(work/f'size_{n}.log').read_text())[1]) for n in ('compiled','reused'))
assert stats('size_reused')['hits']>2000 and reused<compiled*1.2,(compiled,reused)
print(f'code size: {compiled} bytes per instruction compiled, {reused} reused')
covered,refused=(stats('userfault-'+phase,'ALL PASS') for phase in ('covered','refused'))
unguarded=[int(re.findall(r'unguarded accesses: (\d+)',(work/f'userfault-{phase}.log').read_text())[-1]) for phase in ('covered','refused')]
assert covered['recorded']>0 and refused['hits']>0 and unguarded[1]==0,(covered,refused,unguarded)
print(f'userfaultfd refused: {refused["hits"]} records reused, none of those without page checks')
shared=(work/'shared.log').read_text()
assert 'jit_dispatch_cache_growth: ALL PASS' in shared and 'disk cache: off' in shared,shared[-2000:]
assert not list((work/'shared').rglob('*.bin')),'cache written to a group-writable directory'
print('group-writable cache directory: cache off, program unaffected')
print('jit_disk_cache: ALL PASS')
PY
