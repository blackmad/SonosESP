#!/usr/bin/env python3
"""
Bundle the household's Sonos Favorites (list + thumbnails) into the firmware.

    uv run --with pillow python scripts/gen_fav_bundle.py --out src/generated/fav_bundle.cpp --tile 140

Run automatically before every build by scripts/fav_bundle_prebuild.py. It
asks a speaker on the LAN for Browse("FV:2"), downloads each favourite's art
from this machine (no SDIO, TLS or DMA limits here), and writes thumbnails
already cropped and scaled the way src/screens/ui_favorites_screen.cpp makes
them: centre-cropped square, bilinear, RGB565, transparent PNG logos composited
on the same dark-or-light backdrop. The panel then shows them at first boot,
with no network, and only downloads art for favourites added since the build.

The output holds the household's favourites, so it is gitignored and is never
generated on CI (see the pre-build script).

Art is matched on the device by the URL it would fetch (favFetchUrl()), which
fav_fetch_url() below mirrors. A favourite whose art URL has changed since the
build simply misses the bundle and is downloaded as before.
"""
import argparse
import hashlib
import html
import io
import os
import re
import socket
import sys
import time
import urllib.parse
import urllib.request


CARD = (0x17, 0x15, 0x13)        # AMB_HEX_CARD
LOGO_LIGHT = (0xED, 0xE9, 0xE1)  # FAV_LOGO_LIGHT
UA = "SonosESP-build"


def discover(timeout=3.0):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(0.3)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    msg = (b'M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: "ssdp:discover"\r\n'
           b"MX: 1\r\nST: urn:schemas-upnp-org:device:ZonePlayer:1\r\n\r\n")
    for _ in range(3):
        for dst in ("239.255.255.250", "255.255.255.255"):
            try:
                s.sendto(msg, (dst, 1900))
            except OSError:
                pass
    ips, end = [], time.time() + timeout
    while time.time() < end:
        try:
            data, addr = s.recvfrom(2048)
        except socket.timeout:
            continue
        if (b"sonos" in data.lower() or b"zoneplayer" in data.lower()) and addr[0] not in ips:
            ips.append(addr[0])
    return ips


def browse_favorites(ip):
    body = ('<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
            's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>'
            '<u:Browse xmlns:u="urn:schemas-upnp-org:service:ContentDirectory:1">'
            "<ObjectID>FV:2</ObjectID><BrowseFlag>BrowseDirectChildren</BrowseFlag><Filter>*</Filter>"
            "<StartingIndex>0</StartingIndex><RequestedCount>100</RequestedCount><SortCriteria></SortCriteria>"
            "</u:Browse></s:Body></s:Envelope>")
    req = urllib.request.Request(
        f"http://{ip}:1400/MediaServer/ContentDirectory/Control", body.encode(),
        {"Content-Type": 'text/xml; charset="utf-8"',
         "SOAPAction": '"urn:schemas-upnp-org:service:ContentDirectory:1#Browse"'})
    resp = urllib.request.urlopen(req, timeout=5).read().decode("utf-8")
    m = re.search(r"<Result>(.*?)</Result>", resp, re.S)
    if not m:
        raise RuntimeError("no Result in Browse response")
    return html.unescape(m.group(1))   # = browseContent()'s decodeHTMLEntities()


def fav_fetch_url(raw):
    """Mirror of favFetchUrl() in ui_favorites_screen.cpp (absolute URLs only)."""
    u = html.unescape(raw).strip()
    if not u or u.startswith("/"):
        return ""   # speaker-relative /getaa: depends on the panel's speaker IP
    if "://sali." in u:
        p = u.find("image=")
        if p >= 0:
            e = u.find("&", p + 6)
            u = urllib.parse.unquote(u[p + 6:] if e < 0 else u[p + 6:e])
    if "cdn-profiles.tunein.com" in u:
        u = u.replace("/logog.", "/logoq.")
    if "cdn-radiotime-logos.tunein.com" in u:
        dot = u.rfind(".")
        if dot >= 2 and u[dot - 1] == "g" and u[dot - 2].isdigit():
            u = u[:dot - 1] + "q" + u[dot:]
    return u


def fetch(url, cache_dir):
    os.makedirs(cache_dir, exist_ok=True)
    path = os.path.join(cache_dir, hashlib.sha1(url.encode()).hexdigest())
    if os.path.exists(path) and time.time() - os.path.getmtime(path) < 24 * 3600:
        with open(path, "rb") as f:
            return f.read()
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    data = urllib.request.urlopen(req, timeout=10).read()
    with open(path, "wb") as f:
        f.write(data)
    return data


def thumbnail(data, tile):
    from PIL import Image   # here, so --empty runs without Pillow
    im = Image.open(io.BytesIO(data))
    im.load()
    if im.mode in ("RGBA", "LA", "P") and (im.mode != "P" or "transparency" in im.info):
        rgba = im.convert("RGBA")
        # decodePNGStb(PNG_STB_BG_AUTO): a mostly dark logo on a see-through
        # ground gets the light backdrop, anything else the dark card.
        px = rgba.getdata()
        n = len(px)
        lum = opaque = clear = 0
        for r, g, b, a in px:
            if a >= 128:
                lum += (r * 77 + g * 150 + b * 29) >> 8
                opaque += 1
            if a < 200:
                clear += 1
        mean = lum // opaque if opaque else 255
        bg = LOGO_LIGHT if (clear > n // 20 and mean < 96) else CARD
        base = Image.new("RGBA", rgba.size, bg + (255,))
        im = Image.alpha_composite(base, rgba)
    im = im.convert("RGB")
    w, h = im.size
    side = min(w, h)
    ox, oy = (w - side) // 2, (h - side) // 2
    im = im.crop((ox, oy, ox + side, oy + side)).resize((tile, tile), Image.BILINEAR)
    out = bytearray()
    for r, g, b in im.getdata():
        v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        out += bytes((v & 0xFF, v >> 8))   # little-endian, as the .565 files hold it
    return bytes(out)


def c_string(s):
    out = []
    for ch in s.encode("utf-8"):
        if ch in (0x22, 0x5C):
            out.append("\\" + chr(ch))
        elif 0x20 <= ch < 0x7F and ch != 0x3F:   # '?' escaped: no trigraphs
            out.append(chr(ch))
        else:
            out.append("\\%03o" % ch)
    return '"' + "".join(out) + '"'


def write_cpp(path, tile, didl, tiles):
    lines = [
        "// GENERATED by scripts/gen_fav_bundle.py - do not edit, do not commit.",
        "// Holds this household's Sonos Favorites; regenerated before every build.",
        '#include "fav_bundle.h"',
        "",
    ]
    for i, (_, px) in enumerate(tiles):
        lines.append(f"static const uint8_t fav_px_{i}[] = {{")
        for o in range(0, len(px), 24):
            lines.append("    " + ",".join(str(b) for b in px[o:o + 24]) + ",")
        lines.append("};")
    lines.append("")
    lines.append(f"extern const int FAV_BUNDLE_TILE = {tile};")
    lines.append(f"extern const int FAV_BUNDLE_COUNT = {len(tiles)};")
    if tiles:
        lines.append("extern const FavBundleTile FAV_BUNDLE_TILES[] = {")
        for i, (url, _) in enumerate(tiles):
            lines.append(f"    {{ {c_string(url)}, fav_px_{i} }},")
        lines.append("};")
    else:
        lines.append("extern const FavBundleTile FAV_BUNDLE_TILES[] = { { nullptr, nullptr } };")
    # Chunked: some compilers cap a single literal's length.
    lines.append("extern const char FAV_BUNDLE_DIDL[] =")
    if didl:
        for o in range(0, len(didl), 200):
            lines.append("    " + c_string(didl[o:o + 200]))
    else:
        lines.append('    ""')
    lines.append(";")
    text = "\n".join(lines) + "\n"
    # Unchanged favourites: leave the file alone so it is not recompiled.
    if os.path.exists(path):
        with open(path) as f:
            if f.read() == text:
                return
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write(text)
    os.replace(tmp, path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--tile", type=int, required=True)
    ap.add_argument("--cache", default=".pio/fav_bundle_cache")
    ap.add_argument("--speaker", help="speaker IP (skips discovery)")
    ap.add_argument("--max-kb", type=int, default=2048,
                    help="cap on the tiles' total size; favourites past it are left "
                         "to download on the device as before (default 2048 = "
                         "~52 tiles at 140px, ~33 at 175px)")
    ap.add_argument("--empty", action="store_true", help="write an empty bundle and exit")
    args = ap.parse_args()

    if args.empty:
        write_cpp(args.out, args.tile, "", [])
        return 0

    ips = [args.speaker] if args.speaker else discover()
    didl = None
    for ip in ips:
        try:
            didl = browse_favorites(ip)
            print(f"[fav-bundle] favorites from {ip}")
            break
        except Exception as e:   # noqa: BLE001 - try the next speaker
            print(f"[fav-bundle] {ip}: {e}")
    if didl is None:
        print("[fav-bundle] no speaker answered")
        return 2

    tiles, seen = [], set()
    tile_bytes = args.tile * args.tile * 2
    max_tiles = max(0, args.max_kb * 1024 // tile_bytes)
    for raw in re.findall(r"<upnp:albumArtURI>(.*?)</upnp:albumArtURI>", didl, re.S):
        url = fav_fetch_url(raw)
        if not url or url in seen:
            continue
        if len(tiles) >= max_tiles:
            # Raw RGB565 is large (39KB at 140px, 61KB at 175px); unbounded, a big
            # favourites list would overflow the app partition and fail the build.
            print(f"[fav-bundle] cap of {args.max_kb} KB reached - later favourites download on the device")
            break
        seen.add(url)
        try:
            tiles.append((url, thumbnail(fetch(url, args.cache), args.tile)))
        except Exception as e:   # noqa: BLE001 - one bad image must not sink the build
            print(f"[fav-bundle] skip {url}: {e}")
    write_cpp(args.out, args.tile, didl, tiles)
    kb = sum(len(p) for _, p in tiles) // 1024
    print(f"[fav-bundle] {len(tiles)} thumbnail(s) at {args.tile}px, {kb} KB -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
