#!/usr/bin/env python3
"""Build sommelier-gaming from Chard's own sommelier binary (one-instruction patch).

Chard (https://github.com/shadowed1/Chard) builds sommelier from shadowed1/chardonnay.
That sommelier sends `org.chromium.arc.session.1` as the window application id in
sl_update_application_id(), then immediately overwrites it with
`org.chromium.guest_os.termina.xprop.*` before the first wl_surface.commit. ChromeOS exo
only allows pointer lock / mouse capture for the first id, so games cannot capture the mouse.

The patch retargets the unconditional branch that follows the first
zaura_surface_set_application_id() call so it jumps to the function exit (the same target
the second call's branch uses). The rest of the binary is unchanged.

Usage: make-sommelier-gaming.py [input] [output]
       defaults: /usr/local/bin/sommelier  steam/build/sommelier-gaming
"""
import hashlib, os, re, struct, subprocess, sys

FUNC = "_Z24sl_update_application_idP10sl_contextP9sl_window"
CALL = "zaura_surface_set_application_id"
# Reference build (Chard 0.50, 2026-11): input/output sha256, for information only.
KNOWN = {"7872c3a8661fc602ffab1043cd8a2bd6a59e45dc6d7efc04f58f0df130d9f9d1":
         "1bfdf09a3937bc1271e1ae023a17ffb8da7c5ee002ef1e4f212cc8781b3b1737"}

here = os.path.dirname(os.path.abspath(__file__))
src = sys.argv[1] if len(sys.argv) > 1 else "/usr/local/bin/sommelier"
out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, "build", "sommelier-gaming")
data = bytearray(open(src, "rb").read())
sha_in = hashlib.sha256(data).hexdigest()

def die(msg):
    sys.exit(f"make-sommelier-gaming: {msg}\n  input: {src} (sha256 {sha_in[:16]})")

dis = subprocess.run(["objdump", "-d", "--no-show-raw-insn", src],
                     capture_output=True, text=True, check=True).stdout
m = re.search(rf"^[0-9a-f]+ <{FUNC}>:\n(.*?)\n\n", dis, re.M | re.S)
if not m:
    die(f"function {FUNC} not found (stripped or different sommelier version)")
ins = []
for line in m.group(1).splitlines():
    p = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(.*)", line)
    if p:
        ins.append((int(p.group(1), 16), p.group(2), p.group(3)))
calls = [i for i, (_, op, arg) in enumerate(ins) if op == "bl" and f"<{CALL}>" in arg]
if len(calls) < 2:
    die(f"expected 2 calls to {CALL}, found {len(calls)}")
def branch_after(i):
    if i + 1 >= len(ins) or ins[i + 1][1] != "b":
        die("unexpected code layout after the application-id call")
    return ins[i + 1][0], int(ins[i + 1][2].split()[0], 16)
pc, old_target = branch_after(calls[0])
_, exit_target = branch_after(calls[1])

# Map the virtual address to a file offset through the program headers.
ph = subprocess.run(["readelf", "-lW", src], capture_output=True, text=True, check=True).stdout
off = None
for l in ph.splitlines():
    f = l.split()
    if f and f[0] == "LOAD":
        foff, vaddr, filesz = int(f[1], 16), int(f[2], 16), int(f[4], 16)
        if vaddr <= pc < vaddr + filesz:
            off = pc - vaddr + foff
if off is None:
    die("cannot map the branch address to a file offset")

word = struct.unpack_from("<I", data, off)[0]
if word >> 26 != 0b000101:
    die(f"instruction at 0x{pc:x} is not a B (0x{word:08x})")
if old_target == exit_target:
    die("already patched (branch already jumps to the function exit)")
imm = ((exit_target - pc) >> 2) & 0x3FFFFFF
struct.pack_into("<I", data, off, (0b000101 << 26) | imm)

os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
with open(out, "wb") as fh:
    fh.write(data)
os.chmod(out, 0o755)
sha_out = hashlib.sha256(data).hexdigest()
note = ""
if sha_in in KNOWN:
    note = " (matches reference build)" if KNOWN[sha_in] == sha_out else " (WARNING: differs from reference build)"
print(f"OK {out}: branch at 0x{pc:x} 0x{old_target:x} -> 0x{exit_target:x}, sha256 {sha_out[:16]}{note}")
