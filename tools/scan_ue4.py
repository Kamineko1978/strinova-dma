#!/usr/bin/env python3
# scan_ue4.py — dump_proc の出力から GObjects / GEngine / UWorld を構造検証で特定
# 使い方: python scan_ue4.py out\
#
# 考え方: シグネチャに頼らず「UE4.25の構造が成立するか」で絞り込む。
#  .text 内の RIP相対参照 → .data 内の候補構造 → FUObjectArray として妥当?
#  .data 内のポインタ → +0x8C0 がViewportっぽい → その+0x78 がWorldっぽい → GEngine候補
import sys, os, struct, bisect

class Mem:
    def __init__(self, outdir):
        self.regions = []   # (va, size, data)
        self.base = 0
        csv = os.path.join(outdir, "regions.csv")
        for line in open(csv, encoding="utf-8", errors="replace"):
            line = line.strip()
            if line.startswith("# base="):
                self.base = int(line.split("=")[1].split()[0], 16)
                continue
            if line.startswith("va,") or not line:
                continue
            parts = line.split(",")
            va = int(parts[0], 16); size = int(parts[1], 16)
            fn = os.path.join(outdir, parts[4])
            try:
                data = open(fn, "rb").read()
            except OSError:
                data = b""
            self.regions.append((va, size, data))
        self.regions.sort()
        self.vas = [r[0] for r in self.regions]
        print(f"[*] {len(self.regions)} regions, module base = 0x{self.base:x}")

    def _loc(self, va):
        i = bisect.bisect_right(self.vas, va) - 1
        if i < 0: return None
        rva, size, data = self.regions[i]
        if va < rva or va >= rva + size: return None
        off = va - rva
        if off >= len(data): return None
        return data, off

    def read(self, va, n):
        loc = self._loc(va)
        if not loc: return None
        data, off = loc
        if off + n > len(data): return None
        return data[off:off+n]

    def r8(self, va):
        b = self.read(va, 8)
        return struct.unpack("<Q", b)[0] if b else 0

    def r4(self, va):
        b = self.read(va, 4)
        return struct.unpack("<I", b)[0] if b else 0

    def in_image(self, va):
        """モジュールイメージ(.text含む)内か — ベースから+0x9000000仮"""
        return self.base <= va < self.base + 0x9000000

    def is_ptr(self, va):
        """ダンプ内のどこかのリージョンを指す有効ポインタか"""
        if va < 0x10000 or va >= 0x800000000000: return False
        return self._loc(va) is not None

# ---------- .text 範囲特定 (モジュール先頭からの大きなimage region) ----------
def find_text_range(m: Mem):
    # モジュールベースから最初のリージョンがほぼイメージ全体
    for va, size, _ in m.regions:
        if va == m.base:
            return m.base, m.base + size
    return m.base, m.base + 0x9000000

# ---------- FUObjectArray 構造検証 ----------
def validate_gobjects(m: Mem, addr):
    # FUObjectArray 内を走査: Objects(FUObjectItem**) → item[0].Object → vtable in image
    for off in (0x10, 0x18, 0x20, 0x28, 0x30):
        objs = m.r8(addr + off)
        if not m.is_ptr(objs): continue
        item0 = m.r8(objs)          # FUObjectItem* (index 0)
        if not m.is_ptr(item0): continue
        obj = m.r8(item0)           # UObject*
        if not m.is_ptr(obj): continue
        vt = m.r8(obj)
        if not m.in_image(vt): continue
        cls = m.r8(obj + 0x10)      # UClass* (ClassPrivate)
        if not m.is_ptr(cls): continue
        vt2 = m.r8(cls)
        if not m.in_image(vt2): continue
        return off
    return None

def scan_gobjects(m: Mem, text_lo, text_hi):
    """.textの RIP相対命令を走査 → .data の FUObjectArray候補"""
    hits = []
    for va, size, data in m.regions:
        if va < text_lo or va > text_hi or len(data) < 16:
            continue
        for i in range(len(data) - 7):
            if data[i] != 0x48: continue
            op = data[i+1]
            if op not in (0x8B, 0x8D): continue      # mov / lea reg, [rip+disp]
            modrm = data[i+2]
            if (modrm & 0xC7) != 0x05: continue      # mod=00 rm=101 = RIP相対
            disp = struct.unpack("<i", data[i+3:i+7])[0]
            insn_va = va + i
            target = insn_va + 7 + disp
            if not (m.base <= target < m.base + 0x9000000):
                continue
            off = validate_gobjects(m, target)
            if off is not None:
                hits.append((target - m.base, insn_va - m.base, off))
                print(f"[+] GObjects候補: offset=0x{target-m.base:x} "
                      f"(ref@+0x{insn_va-m.base:x}, Objects@+0x{off:x})")
    return hits

# ---------- GEngine / UWorld 検証 ----------
def validate_world(m: Mem, w):
    # UWorld候補: +0x30 PersistentLevel が有効ptr, それのvtableがimage内
    lvl = m.r8(w + 0x30)
    if not m.is_ptr(lvl): return False
    return m.in_image(m.r8(lvl))

def scan_gengine(m: Mem):
    """.data内ポインタp: p+0x8C0 → viewport, viewport+0x78 → world(検証)"""
    cands = []
    for va, size, data in m.regions:
        if m.in_image(va):
            continue  # .dataスキャンは image外のヒープでも可だが重いのでイメージ内も対象にする
    # image の .data 部分も含め全リージョンのqwordを見る (遅いが確実)
    for va, size, data in m.regions:
        n = len(data) - 8
        for i in range(0, n, 8):
            p = struct.unpack("<Q", data[i:i+8])[0]
            if not m.is_ptr(p):
                continue
            gvc = m.r8(p + 0x8C0)
            if not m.is_ptr(gvc):
                continue
            w = m.r8(gvc + 0x78)
            if not m.is_ptr(w):
                continue
            if validate_world(m, w):
                cands.append((va + i, p, gvc, w))
    # p を保持している変数を探す = GEngine
    print(f"[*] GEngineオブジェクト候補: {len(cands)}")
    gengine_ofs = []
    for loc, p, gvc, w in cands[:8]:
        print(f"    engine_obj=0x{p:x} viewport=0x{gvc:x} world=0x{w:x} (ptr@0x{loc:x})")
    # モジュール内 .data から p へのポインタを探す
    for va, size, data in m.regions:
        if not m.in_image(va):
            continue
        n = len(data) - 8
        for i in range(0, n, 8):
            q = struct.unpack("<Q", data[i:i+8])[0]
            for _, p, gvc, w in cands[:4]:
                if q == p:
                    gengine_ofs.append(va + i - m.base)
                    print(f"[+] GEngine: offset=0x{va+i-m.base:x}")
    return cands, gengine_ofs

def main():
    outdir = sys.argv[1] if len(sys.argv) > 1 else "out"
    m = Mem(outdir)
    lo, hi = find_text_range(m)
    print(f"[*] module range ~ 0x{lo:x} - 0x{hi:x}")
    print("[*] scanning GObjects...")
    gobj = scan_gobjects(m, lo, hi)
    if not gobj:
        print("[-] GObjects未検出 — リージョンが足りないか構造変化")
    print("[*] scanning GEngine/World chain...")
    cands, gofs = scan_gengine(m)
    if not gofs:
        print("[-] GEngine未検出 — viewport構造が違う可能性")
    print("\n=== 結果を offsets.h に転記 ===")

if __name__ == "__main__":
    main()
