"""Compare two PS2X_NET_FINEHASH files: first vblank where any 256-byte block differs, and which blocks (as address ranges).

usage: finehash_compare.py a.fine b.fine [--frames N]   (N: also list the differing ranges for N frames after the first)
"""
import sys
import numpy as np

BLOCK = 256
N_EE, N_IOP, N_SPR = 32 * 1024 * 1024 // BLOCK, 2 * 1024 * 1024 // BLOCK, 16 * 1024 // BLOCK
REC = 1 + N_EE + N_IOP + N_SPR
AREAS = [("EE", 0, N_EE), ("IOP", N_EE, N_EE + N_IOP), ("SPR", N_EE + N_IOP, REC - 1)]


def ranges(idx):
    out = []
    for i in idx:
        if out and i == out[-1][1] + 1:
            out[-1][1] = i
        else:
            out.append([i, i])
    return out


def describe(diff_blocks):
    lines = []
    for name, lo, hi in AREAS:
        sel = diff_blocks[(diff_blocks >= lo) & (diff_blocks < hi)] - lo
        if len(sel) == 0:
            continue
        rs = ranges(sel.tolist())
        lines.append(f"  {name}: {len(sel)} blocks in {len(rs)} ranges")
        for a, b in sorted(rs, key=lambda r: r[0] - r[1])[:12]:
            lines.append(f"    0x{a * BLOCK:x}-0x{(b + 1) * BLOCK:x}  ({(b - a + 1) * BLOCK} bytes) {name}")
    return lines


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    extra = 0
    if "--frames" in sys.argv:
        extra = int(sys.argv[sys.argv.index("--frames") + 1])
        args = [a for a in args if a != str(extra)]
    a = np.memmap(args[0], dtype=np.uint64, mode="r")
    b = np.memmap(args[1], dtype=np.uint64, mode="r")
    na, nb = len(a) // REC, len(b) // REC
    n = min(na, nb)
    a = a[: n * REC].reshape(n, REC)
    b = b[: n * REC].reshape(n, REC)
    first = None
    step = 64
    for s in range(0, n, step):
        d = np.any(a[s : s + step, 1:] != b[s : s + step, 1:], axis=1)
        if d.any():
            first = s + int(np.argmax(d))
            break
    print(f"frames compared {n} (run a {na}, run b {nb})")
    if first is None:
        print("IDENTICAL: no block differs")
        return 0
    if a[first, 0] != b[first, 0]:
        print(f"note: tick mismatch at record {first}: {a[first, 0]} vs {b[first, 0]}")
    for f in range(first, min(n, first + 1 + extra)):
        blocks = np.nonzero(a[f, 1:] != b[f, 1:])[0]
        tag = "FIRST DIFFERENCE" if f == first else "then"
        print(f"{tag} at vblank {int(a[f, 0])}: {len(blocks)} blocks differ")
        print("\n".join(describe(blocks)))
    return 1


if __name__ == "__main__":
    sys.exit(main())
