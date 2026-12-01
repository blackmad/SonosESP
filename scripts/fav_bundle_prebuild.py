#
# fav_bundle_prebuild.py - refresh src/generated/fav_bundle.cpp before each build.
#
# Runs scripts/gen_fav_bundle.py (through `uv run --with pillow`, so PlatformIO's
# own Python needs nothing installed) to bundle this household's Sonos Favorites
# and their thumbnails into the firmware. See that script for what it writes.
#
# Graceful by design - a build never fails because of this:
#   - CI (CI=true), or FAV_BUNDLE=0: an EMPTY bundle. The generated file holds
#     personal data, so release and nightly builds must never carry it.
#   - no speaker on the LAN, no uv, no network: the last generated bundle is
#     kept as it is, or an empty one is written if there is none yet.
#
import os
import shutil
import subprocess
import sys

Import("env")  # noqa: F821  (provided by PlatformIO/SCons)

project = env.subst("$PROJECT_DIR")  # noqa: F821
out = os.path.join(project, "src", "generated", "fav_bundle.cpp")
gen = os.path.join(project, "scripts", "gen_fav_bundle.py")

# FAV_TILE = SMIN(140) against the 800x480 design (include/ui_scale.h).
_bf = env.GetProjectOption("build_flags", "")  # noqa: F821  (list or str by version)
flags = " ".join(_bf if isinstance(_bf, list) else str(_bf).split())
size = 7 if "-DSCREEN_SIZE=7" in flags else 4
dw, dh = (1024, 600) if size == 7 else (800, 480)
tile = min(140 * dw // 800, 140 * dh // 480)


def run(args, timeout):
    return subprocess.run(args, cwd=project, timeout=timeout)


def write_empty():
    run([sys.executable, gen, "--out", out, "--tile", str(tile), "--empty"], 30)


try:
    if os.environ.get("CI") == "true" or os.environ.get("FAV_BUNDLE") == "0":
        print("[fav-bundle] disabled (CI or FAV_BUNDLE=0): empty bundle")
        write_empty()
    else:
        uv = shutil.which("uv")
        ok = False
        if uv:
            r = run([uv, "run", "--quiet", "--no-project", "--with", "pillow", "python", gen,
                     "--out", out, "--tile", str(tile)], 120)
            ok = r.returncode == 0
        else:
            print("[fav-bundle] uv not found - skipping refresh")
        if not ok:
            # A kept bundle is only useful at this board's tile size; one left by
            # a build for the other screen would be linked in and never used.
            prev = open(out).read(4096) if os.path.exists(out) else ""
            if ("FAV_BUNDLE_TILE = %d;" % tile) in prev:
                print("[fav-bundle] refresh failed - keeping the previous bundle")
            else:
                print("[fav-bundle] refresh failed - no bundle for %dpx tiles, writing an empty one" % tile)
                write_empty()
except Exception as e:  # noqa: BLE001 - never fail the build over this
    print("[fav-bundle] error: %s" % e)
    if not os.path.exists(out):
        try:
            write_empty()
        except Exception:  # noqa: BLE001
            pass
