#!/usr/bin/env python3
"""Unpacks Debian 12's arm64 packages, with what they depend on, to build programs
for all of today's distributions against. usage: sysroot.py <folder> <package>..."""
import hashlib, lzma, os, re, subprocess, sys, urllib.request

M = "https://deb.debian.org/debian/"
to, want = sys.argv[1], sys.argv[2:]
os.makedirs(to + "/debs", exist_ok=True)
index, gives = {}, {}
for p in lzma.decompress(urllib.request.urlopen(M + "dists/bookworm/main/binary-arm64/Packages.xz").read()).decode().split("\n\n"):
    f = dict(re.findall(r"^([A-Za-z0-9-]+): (.*)$", p, re.M))
    if "Package" in f:
        index[f["Package"]] = f
        for v in f.get("Provides", "").split(","):
            gives.setdefault(v.split("(")[0].strip(), f["Package"])
done = set()
while want:
    n = want.pop()
    n = n if n in index else gives.get(n)
    if not n or n in done:
        continue
    done.add(n)
    f = index[n]
    deb = to + "/debs/" + os.path.basename(f["Filename"])
    if not os.path.exists(deb):
        data = urllib.request.urlopen(M + f["Filename"]).read()
        if hashlib.sha256(data).hexdigest() != f["SHA256"]:
            sys.exit("not what it should be: " + n)
        open(deb, "wb").write(data)
    subprocess.run(["dpkg-deb", "-x", deb, to], check=True)
    want += [d.split("|")[0].split("(")[0].split(":")[0].strip() for d in f.get("Depends", "").split(",") if d.strip()]
# Libraries that are only a link to /lib/...: nothing in here may lead outside, so
# the linker gets a note of its own in <folder>/ld; it looks for them in the folder
os.makedirs(to + "/ld", exist_ok=True)
lib = to + "/usr/lib/aarch64-linux-gnu/"
for x in os.listdir(lib):
    p = lib + x
    if not x.endswith(".so"):
        continue
    if os.path.islink(p):
        t = os.readlink(p)
    elif os.path.getsize(p) < 200:  # as some versions of tar save it
        t = open(p, errors="replace").read().strip()
    else:
        continue
    if re.fullmatch(r"/lib/[A-Za-z0-9_./+-]+", t) and ".." not in t and os.path.exists(to + t):
        open(to + "/ld/" + x, "w").write("INPUT(%s)\n" % t)
# Small ones that a system may not have become part of what is built
for x in ("libxcb-keysyms", "libxcb-randr", "libxcb-xfixes", "libxcb-shm", "libxcb-sync", "libxcb-present", "libxcb-dri3", "libX11-xcb", "libxshmfence"):
    if os.path.exists(lib + x + ".a"):
        open(to + "/ld/" + x + ".so", "w").write("INPUT(/usr/lib/aarch64-linux-gnu/%s.a)\n" % x)
# pkg-config has to say so too
os.makedirs(to + "/ld/pkgconfig", exist_ok=True)
for x in os.listdir(lib + "pkgconfig"):
    t = open(lib + "pkgconfig/" + x).read()
    if any(os.path.exists(to + "/ld/lib" + l + ".so") for l in re.findall(r"-l(\S+)", "".join(re.findall(r"^Libs:.*$", t, re.M)))):
        open(to + "/ld/pkgconfig/" + x, "w").write(re.sub(r"^libdir=.*$", "libdir=/ld", t, flags=re.M))
print(len(done), "packages")
