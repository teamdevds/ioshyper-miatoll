#!/usr/bin/env python3
"""Metal's compiled shader stages packed into one file for the small image (HakiosMetal: compiler.cpp stagePack).

    metal-cache-pack.py OUT.pack GENERATION DIR [DIR...]

Every DIR/*.stage whose name begins with GENERATION- (the compiler build the image carries; another build's are never
looked up) goes in once; GENERATION "auto" is the one most of them are. Format: "HMSP", a u32 count, then per stage a u32 name length, the name as stageCacheName
gives it ("/GEN-HASH.stage"), a u32 file length and the file. Little-endian."""
import os, struct, sys

def main():
    if len(sys.argv) < 4:
        print(__doc__, file=sys.stderr)
        return 2
    out, gen, dirs = sys.argv[1], sys.argv[2], sys.argv[3:]
    if gen == "auto":
        import collections
        gens = collections.Counter(n.split("-", 1)[0] for d in dirs for n in os.listdir(d) if n.endswith(".stage") and "-" in n)
        if not gens:
            print(f"{out}: no stages in {' '.join(dirs)}", file=sys.stderr)
            return 1
        gen = gens.most_common(1)[0][0]
    stages = {}
    for d in dirs:
        for n in sorted(os.listdir(d)):
            if n.endswith(".stage") and n.startswith(gen + "-") and n not in stages:
                with open(os.path.join(d, n), "rb") as f:
                    stages[n] = f.read()
    with open(out + ".tmp", "wb") as f:
        f.write(b"HMSP")
        f.write(struct.pack("<I", len(stages)))
        for n, data in sorted(stages.items()):
            name = ("/" + n).encode()
            f.write(struct.pack("<I", len(name)) + name + struct.pack("<I", len(data)) + data)
    os.replace(out + ".tmp", out)
    print(f"{out}: {len(stages)} stages of generation {gen}, {os.path.getsize(out)} bytes")
    return 0

sys.exit(main())
