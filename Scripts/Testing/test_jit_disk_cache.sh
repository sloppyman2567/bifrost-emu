#!/usr/bin/env bash
# Persistent JIT cache (BIFROST_JIT_DISK_CACHE): a run records translations,
# later runs at other ASLR bases reuse them with the same results, verify
# mode finds every reused record equal to a fresh compile, damaged files and
# a small budget degrade to compiling, concurrent writers are merged, the
# same file-backed code mapped below and above 4 GiB records the same bytes
# (verify finds no mismatch, the other address reuses it), a
# codegen switch selects another fingerprint, a new build prunes older ones
# without dropping what it records, and a cache directory that others can
# write to keeps the cache off.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=${BIFROST_EMU:-$repo/bifrost-emu}
fixture="$repo/External/frostjit/Tests/Unit/jit_dispatch_cache_growth.elf"
if [[ "$emu" != /* ]]; then emu="$PWD/$emu"; fi
relocated="$repo/External/frostjit/Tests/Unit/jit_disk_cache_relocated.elf"
countdown="$repo/External/frostjit/Tests/Unit/jit_countdown.elf"
for f in "$fixture" "$relocated" "$countdown"; do
    if [[ ! -f "$f" ]]; then echo "Missing $(basename "$f"); build with make setup-tests" >&2; exit 1; fi
    if [[ "${f%.elf}.c" -nt "$f" ]]; then echo "Stale $(basename "$f"); rebuild with make setup-tests" >&2; exit 1; fi
done
work=$(mktemp -d /tmp/bifrost-disk-cache-test.XXXXXX)
trap 'rm -rf -- "$work"' EXIT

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
# The v5 index saves a pread but its lengths are only hints. Check an
# independent CRC32C and reject a stale format or inconsistent lengths.
python3 - "$work" <<'PY_CACHE'
import pathlib, struct, sys
root=pathlib.Path(sys.argv[1])
main=next((root/'cache').glob('*/*/main.bin'))
data=bytearray(main.read_bytes())
assert struct.unpack_from('<I',data,4)[0]==6
offset,count=struct.unpack_from('<QQ',data,32)
assert count>1000 and offset+count*24==len(data)
_,start,size,_=struct.unpack_from('<QQII',data,offset)
assert size==struct.unpack_from('<I',data,start+4)[0]
record=data[start:start+size]
expected=struct.unpack_from('<I',record,32)[0]
record[32:36]=bytes(4)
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
    if name=='stale': struct.pack_into('<I',changed,4,5)
    else:
        for at in range(offset,len(data),24):
            size=struct.unpack_from('<I',data,at+16)[0]
            struct.pack_into('<I',changed,at+16,size-8)
    path.write_bytes(changed)
PY_CACHE
run stale BIFROST_JIT_DISK_CACHE_DIR="$work/stale"
run length BIFROST_JIT_DISK_CACHE_DIR="$work/length"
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
# budget, and what the build records must fit in the rest. A budget just above what the three older builds use prunes one
# of them and leaves room for the new one. (The directories differ in size by about 10%, and which one sorts first changes
# with every build, so the budget comes from their total and not from any one of them.)
old_bytes=$(file_bytes "$work/cache")
prune_mb=$(( (old_bytes + 1048575) / 1048576 ))
run pruned BIFROST_NO_SELFLOOP=1 BIFROST_JIT_DISK_CACHE_MB=$prune_mb
fingerprints_after_prune=$(ls -d "$work"/cache/*/* | wc -l)
pruned_bytes=$(file_bytes "$work/cache")
relocated_run() {  # relocated_run LOG ADDRESS [ENV...]: the code page mapped at ADDRESS
    local log=$1 address=$2; shift 2
    env -u BIFROST_ROOT -u BIFROST_JIT_CACHE_APP BIFROST_JIT_DISK_CACHE_DIR="$work/relocated-cache" \
        BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=0 "$@" timeout -s KILL 60 "$emu" --verbose "$relocated" "$address" \
        "$work/kernel.bin" > "$work/$log.log" 2>&1
}
relocated_run relocated_low 0x10000000 BIFROST_JIT_DISK_CACHE=verify
relocated_run relocated_high 0x7000000000 BIFROST_JIT_DISK_CACHE=verify
relocated_run relocated_reuse 0x7000000000 BIFROST_JIT_DISK_CACHE=1
# Same threaded loop at placements whose low 32 bits differ.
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
mkdir -m 0775 "$work/shared"
env -u BIFROST_ROOT BIFROST_JIT_DISK_CACHE=1 BIFROST_JIT_DISK_CACHE_DIR="$work/shared" \
    timeout -s KILL 60 "$emu" --verbose "$fixture" > "$work/shared.log" 2>&1
python3 - "$work" "$budget_bytes" "$fingerprints_after_prune" "$pruned_bytes" "$prune_mb" <<'PY'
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
def files(name):
    found=re.findall(r'\[JIT\] disk cache files: mapped=([\d.]+) MiB resident=([\d.]+) MiB',(work/f'{name}.log').read_text())
    assert found,(name,'no mapped-file statistics')
    return float(found[-1][0]),float(found[-1][1])
used=stats('resident')
mapped,resident=files('resident')
assert used['indexed']>1000 and used['hits']>0.9*(used['hits']+used['misses']),used  # indexed: main.bin's records
assert mapped>0.5 and resident<0.25*mapped,(mapped,resident)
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
assert int(sys.argv[3])<4 and int(sys.argv[4])<=int(sys.argv[5])<<20,sys.argv[3:]
print(f"new build: older fingerprints pruned to {sys.argv[3]} directories, {pruned['recorded']} recorded, none dropped")
moved=lambda name: stats(name,'jit_disk_cache_relocated: ALL PASS')
low,high,again=moved('relocated_low'),moved('relocated_high'),moved('relocated_reuse')
assert low['typed']>0 and high['typed']>0 and low['typed_mismatches']==high['typed_mismatches']==0,(low,high)
assert low['recorded']>100 and high['verify_mismatches']==0 and high['hits']>100,(low,high)
assert 'differs from a fresh compile' not in (work/'relocated_high.log').read_text()
assert again['hits']>100 and again['misses']<=10,again
print(f"code moved from 0x10000000 to 0x7000000000: {high['hits']} records equal to fresh compiles, {again['hits']} reused")
mt_low,mt_proof,mt_reused=map(moved,('relocated-mt-low','relocated-mt-high','relocated-mt-replay'))
assert mt_low['recorded'] and mt_proof['hits'] and mt_reused['hits'], (mt_low,mt_proof,mt_reused)
assert mt_proof['typed_mismatches']==mt_proof['verify_mismatches']==0,mt_proof
# Aggregate cache hits can all come from libc. Confirm the file-backed
# five-instruction target loop itself has an MT record with a typed
# entry-stop immediate; it must now survive the shifted proof.
loop_words=struct.pack('<5I',0xca030042,0x8b000042,0x93c21c42,0xf1000400,0x54ffff81)
found=False
for main in (work/'relocated-mt-cache').glob('*/*/main.bin'):
    data=main.read_bytes()
    index,count=struct.unpack_from('<2Q',data,32)
    for at in range(index,index+count*24,24):
        _,start,_,_=struct.unpack_from('<QQII',data,at)
        if data[start+40]!=1 or data[start+41]!=0: continue
        if struct.unpack_from('<Q',data,start+16)[0]!=12: continue
        component=struct.unpack_from('<7I',data,start+48)
        _,nr,ne,nf,nw,_,_=component
        roff=start+48+72  # record header, then sizeof(NativeBody)
        words=roff+24*(nr+ne)+8*nf
        if nw!=5 or data[words:words+20]!=loop_words: continue
        found |= any(data[roff+24*j+4]==8 for j in range(nr))
assert found,'no MT self-loop record with a typed stop PC'
print('MT self-loop: cache records survive changing the guest stop-PC address')
first,second,proof=(stats('countdown-'+phase,'jit_countdown: fault frames PASS')
                    for phase in ('record','replay','verify'))
assert first['recorded']>0 and second['hits']>0 and proof['hits']>0,(first,second,proof)
assert proof['typed_mismatches']==proof['verify_mismatches']==0,proof
print('pinned countdown: both load sites, first and later signal frames correct')
shared=(work/'shared.log').read_text()
assert 'jit_dispatch_cache_growth: ALL PASS' in shared and 'disk cache: off' in shared,shared[-2000:]
assert not list((work/'shared').rglob('*.bin')),'cache written to a group-writable directory'
print('group-writable cache directory: cache off, program unaffected')
print('jit_disk_cache: ALL PASS')
PY
