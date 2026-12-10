"""Netplay phase 1 (reference/netplay_plan.md section 10): compare two games' per-frame checksum logs.

  python scripts/desync_compare.py A.hash B.hash            first differing vblank + which memory regions differ,
                                                            and how many frames match / differ in all
  python scripts/desync_compare.py --dumps dirA dirB        byte compare of two PS2X_NET_HASH_DUMP folders:
                                                            differing address ranges per memory (ee / spr / vu0 /
                                                            iop / vu1), largest first
Logs come from PS2X_NET_HASH=<file>: "<tick> <total> r00..r31 spr vu0 iop [vu1]".
"""
import os
import sys

NAMES = [f"EE {i:02d}-{i + 1:02d} MiB" for i in range(32)] + ["scratchpad", "VU0", "IOP RAM", "VU1"]


def load(path):
    frames = {}
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) < 3:
                continue
            frames[int(parts[0])] = parts[1:]
    return frames


def compare_logs(a_path, b_path):
    a, b = load(a_path), load(b_path)
    common = sorted(set(a) & set(b))
    if not common:
        print("no vblank numbers in common")
        return 2
    same = diff = 0
    first = None
    for tick in common:
        if a[tick] == b[tick]:
            same += 1
        else:
            diff += 1
            if first is None:
                first = tick
    print(f"frames compared {len(common)} (vblank {common[0]}..{common[-1]}): identical {same}, different {diff}")
    if first is None:
        print("IDENTICAL")
        return 0
    regions = [NAMES[i] for i, (x, y) in enumerate(zip(a[first][1:], b[first][1:])) if x != y]
    print(f"FIRST DIFFERENCE at vblank {first}: {', '.join(regions)}")
    # the next few frames: does the difference spread?
    for tick in [t for t in common if t > first][:5]:
        r = [NAMES[i] for i, (x, y) in enumerate(zip(a[tick][1:], b[tick][1:])) if x != y]
        print(f"  vblank {tick}: {len(r)} regions differ")
    print(f"next: run both again with PS2X_NET_HASH_DUMP={first}:<dir> and compare with --dumps")
    return 1


def ranges(x, y, base=0, gap=16):
    """differing byte ranges (merged when closer than gap bytes)"""
    out = []
    n = min(len(x), len(y))
    i = 0
    # fast skip of equal 4 KiB pages
    while i < n:
        if x[i:i + 4096] == y[i:i + 4096]:
            i += 4096
            continue
        end = min(n, i + 4096)
        for j in range(i, end):
            if x[j] != y[j]:
                if out and j - out[-1][1] <= gap:
                    out[-1][1] = j + 1
                else:
                    out.append([j, j + 1])
        i = end
    return [(base + s, base + e) for s, e in out]


def compare_dumps(da, db):
    total = 0
    for name in ("ee", "spr", "vu0", "iop", "vu1"):
        pa, pb = os.path.join(da, name + ".bin"), os.path.join(db, name + ".bin")
        if not (os.path.exists(pa) and os.path.exists(pb)):
            continue
        x, y = open(pa, "rb").read(), open(pb, "rb").read()
        r = ranges(x, y)
        nbytes = sum(e - s for s, e in r)
        total += nbytes
        print(f"{name}: {len(r)} differing ranges, {nbytes} bytes")
        for s, e in sorted(r, key=lambda se: se[0] - se[1])[:25]:
            sample_a = x[s:min(e, s + 16)].hex()
            sample_b = y[s:min(e, s + 16)].hex()
            print(f"  0x{s:08x}-0x{e:08x} ({e - s} bytes)  A {sample_a}  B {sample_b}")
    print("IDENTICAL" if total == 0 else f"{total} bytes differ")
    return 0 if total == 0 else 1


if __name__ == "__main__":
    args = sys.argv[1:]
    if len(args) == 3 and args[0] == "--dumps":
        sys.exit(compare_dumps(args[1], args[2]))
    if len(args) == 2:
        sys.exit(compare_logs(args[0], args[1]))
    print(__doc__)
    sys.exit(2)
