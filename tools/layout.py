"""Fixed guest load addresses for the recompiled modules (same order as Horizon: main, subsdk*, sdk)."""
import json
import os

ORDER = ["main", "subsdk0", "sdk"]
BASE0 = 0x08000000
ALIGN = 0x200000


def layout(exefs_dir):
    meta = json.load(open(os.path.join(exefs_dir, "modules.json")))
    out, cur = {}, BASE0
    for m in ORDER:
        base = (cur + ALIGN - 1) & ~(ALIGN - 1)
        size = meta[m]["image_size"] + meta[m]["bss_size"]
        out[m] = {"base": base, "image_size": meta[m]["image_size"], "bss_size": meta[m]["bss_size"]}
        cur = base + size
    # rtld (process entry, does dynamic linking) sits just below main, like on Horizon
    out["rtld"] = {"base": BASE0 - ALIGN, "image_size": meta["rtld"]["image_size"], "bss_size": meta["rtld"]["bss_size"]}
    # NRO modules captured at runtime: fixed slots (runtime/ro.c)
    for m, v in meta.items():
        if "nro_slot" in v:
            out[m] = {"base": 0x5000000000 + 0x10000000 * v["nro_slot"], "image_size": v["image_size"], "bss_size": v["bss_size"]}
    return out


if __name__ == "__main__":
    import sys
    for m, v in layout(sys.argv[1]).items():
        print(f"{m:8s} base {v['base']:#012x}  end {v['base'] + v['image_size'] + v['bss_size']:#012x}")
