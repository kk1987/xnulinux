#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Mac-free IPSW catalog, HTTP-Range extractor, AEA decryptor, and trustcache builder for xnulinux.

Subcommands:
  list   List available UniversalMac (VirtualMac2,1) macOS IPSW releases from Apple mesu + ipsw.me.
  info   Inspect BuildManifest.plist via HTTP Range (or local IPSW) and print component metadata JSON.
  fetch  Download/extract only the components xnulinux needs (KernelCache, StaticTrustCache,
         OS root DMG, Cryptex1 SystemOS & AppOS DMGs), unwrap AEA FCS keys, decrypt DMGs, and
         write the build's trust cache as trustcache-apple.bin (a slot's trust cache adds
         /etc/xnulinux/local-cdhashes.txt to it when it is installed: xnulinux_host.install_trustcache).
         The default output directory is IPSW_CACHE/<BUILD> (scripts/xnulinux_host.py).

Pure Python stdlib on the host (uses `curl` for resumable HTTP Range transfers and blacktop's `ipsw`
from PATH, or from the BUILD_IMAGE Docker image of /etc/xnulinux.conf, for IM4P/AEA operations).
"""

from __future__ import annotations

import argparse
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import urllib.request
import zlib
from pathlib import Path

from xnulinux_host import conf, ipsw_cache

MESU_URL = "https://mesu.apple.com/assets/macos/com_apple_macOSIPSW/com_apple_macOSIPSW.xml"
IPSW_ME_URL = "https://api.ipsw.me/v4/device/VirtualMac2,1?type=ipsw"
REPO_ROOT = Path(__file__).resolve().parent.parent


def http_get_bytes(url: str, start: int | None = None, end: int | None = None, timeout: int = 30) -> bytes:
    headers = {"User-Agent": "xnulinux-ipsw-tool/1.0"}
    if start is not None and end is not None:
        headers["Range"] = f"bytes={start}-{end}"
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def http_head_size(url: str, timeout: int = 30) -> int:
    req = urllib.request.Request(url, method="HEAD", headers={"User-Agent": "xnulinux-ipsw-tool/1.0"})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        cl = resp.headers.get("Content-Length")
        if cl is not None:
            return int(cl)
    # Fallback to Range 0-0 Content-Range
    req = urllib.request.Request(url, headers={"User-Agent": "xnulinux-ipsw-tool/1.0", "Range": "bytes=0-0"})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        cr = resp.headers.get("Content-Range", "")
        if "/" in cr:
            return int(cr.rsplit("/", 1)[1])
    raise RuntimeError(f"Unable to determine Content-Length for {url}")


class RemoteZipEntry:
    __slots__ = ("filename", "compress_type", "crc", "compress_size", "file_size", "local_header_offset")

    def __init__(self, filename: str, compress_type: int, crc: int, compress_size: int, file_size: int, local_header_offset: int):
        self.filename = filename
        self.compress_type = compress_type
        self.crc = crc
        self.compress_size = compress_size
        self.file_size = file_size
        self.local_header_offset = local_header_offset


class RemoteZipReader:
    """Minimal ZIP/ZIP64 reader over HTTP Range (or local file) using Python stdlib only."""

    def __init__(self, source: str):
        self.source = source
        self.is_remote = source.startswith(("http://", "https://"))
        self.size = http_head_size(source) if self.is_remote else os.path.getsize(source)
        self._fp = None if self.is_remote else open(source, "rb")
        self.entries: dict[str, RemoteZipEntry] = {}
        self._parse_central_directory()

    def close(self) -> None:
        if self._fp is not None:
            self._fp.close()
            self._fp = None

    def __enter__(self) -> "RemoteZipReader":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def read_range(self, start: int, length: int) -> bytes:
        if length <= 0:
            return b""
        if self.is_remote:
            return http_get_bytes(self.source, start, start + length - 1, timeout=60)
        assert self._fp is not None
        self._fp.seek(start)
        return self._fp.read(length)

    def _parse_central_directory(self) -> None:
        tail_len = min(65536 + 128, self.size)
        tail_start = self.size - tail_len
        tail = self.read_range(tail_start, tail_len)
        eocd_pos = tail.rfind(b"PK\x05\x06")
        if eocd_pos < 0:
            raise RuntimeError("ZIP End-of-Central-Directory not found")
        cd_size, cd_offset = struct.unpack_from("<II", tail, eocd_pos + 12)
        if cd_size == 0xFFFFFFFF or cd_offset == 0xFFFFFFFF:
            loc_pos = tail.rfind(b"PK\x06\x07", 0, eocd_pos)
            if loc_pos < 0:
                raise RuntimeError("ZIP64 EOCD locator not found")
            z64_eocd_off = struct.unpack_from("<Q", tail, loc_pos + 8)[0]
            z64 = self.read_range(z64_eocd_off, 56)
            if not z64.startswith(b"PK\x06\x06"):
                raise RuntimeError("Invalid ZIP64 EOCD signature")
            cd_size, cd_offset = struct.unpack_from("<QQ", z64, 40)

        cd = self.read_range(cd_offset, cd_size)
        pos = 0
        end = len(cd)
        while pos + 46 <= end:
            if cd[pos:pos + 4] != b"PK\x01\x02":
                raise RuntimeError(f"Bad central directory signature at {pos}")
            (
                comp_type,
                _mod_t,
                _mod_d,
                crc,
                comp_size,
                uncomp_size,
                name_len,
                extra_len,
                comment_len,
                _disk_no,
                _int_attr,
                _ext_attr,
                lh_off,
            ) = struct.unpack_from("<HHHIIIHHHHHII", cd, pos + 10)
            name_start = pos + 46
            extra_start = name_start + name_len
            name = cd[name_start:extra_start].decode("utf-8", "replace")
            extra = cd[extra_start:extra_start + extra_len]
            # Parse ZIP64 extra field (header ID 0x0001)
            epos = 0
            while epos + 4 <= len(extra):
                hid, hsz = struct.unpack_from("<HH", extra, epos)
                edata = extra[epos + 4:epos + 4 + hsz]
                epos += 4 + hsz
                if hid == 0x0001:
                    qpos = 0
                    if uncomp_size == 0xFFFFFFFF and qpos + 8 <= len(edata):
                        uncomp_size = struct.unpack_from("<Q", edata, qpos)[0]
                        qpos += 8
                    if comp_size == 0xFFFFFFFF and qpos + 8 <= len(edata):
                        comp_size = struct.unpack_from("<Q", edata, qpos)[0]
                        qpos += 8
                    if lh_off == 0xFFFFFFFF and qpos + 8 <= len(edata):
                        lh_off = struct.unpack_from("<Q", edata, qpos)[0]
                        qpos += 8
            self.entries[name] = RemoteZipEntry(name, comp_type, crc, comp_size, uncomp_size, lh_off)
            pos = extra_start + extra_len + comment_len

    def data_offset(self, name: str) -> int:
        e = self.entries[name]
        lh = self.read_range(e.local_header_offset, 30)
        if not lh.startswith(b"PK\x03\x04"):
            raise RuntimeError(f"Bad local file header for {name}")
        nlen, elen = struct.unpack_from("<HH", lh, 26)
        return e.local_header_offset + 30 + nlen + elen

    def read_entry(self, name: str) -> bytes:
        e = self.entries[name]
        doff = self.data_offset(name)
        raw = self.read_range(doff, e.compress_size)
        if e.compress_type == 0:
            data = raw
        elif e.compress_type == 8:
            data = zlib.decompress(raw, -15)
        else:
            raise RuntimeError(f"Unsupported ZIP compression method {e.compress_type} for {name}")
        if len(data) != e.file_size:
            raise RuntimeError(f"Size mismatch for {name}: expected {e.file_size}, got {len(data)}")
        if (zlib.crc32(data) & 0xFFFFFFFF) != e.crc:
            raise RuntimeError(f"CRC32 mismatch for {name}")
        return data


def query_catalog() -> list[dict]:
    """Return list of {version, build, url, signed, source} sorted newest-first."""
    by_build: dict[str, dict] = {}
    # 1. ipsw.me (includes historical versions like 27.2.1, 27.2, 27.3)
    try:
        raw = http_get_bytes(IPSW_ME_URL, timeout=20)
        data = json.loads(raw.decode("utf-8"))
        for fw in data.get("firmwares", []):
            bld = fw.get("buildid", "")
            url = fw.get("url", "")
            ver = fw.get("version", "")
            if bld and url:
                by_build[bld] = {
                    "version": ver,
                    "build": bld,
                    "url": url,
                    "signed": bool(fw.get("signed", False)),
                    "source": "ipsw.me",
                }
    except Exception as exc:
        print(f"warning: ipsw.me query failed: {exc}", file=sys.stderr)

    # 2. Apple official mesu catalog (always authoritative for latest signed release)
    try:
        raw = http_get_bytes(MESU_URL, timeout=20)
        pl = plistlib.loads(raw)
        vmac = (
            pl.get("MobileDeviceSoftwareVersionsByVersion", {})
            .get("1", {})
            .get("MobileDeviceSoftwareVersions", {})
            .get("VirtualMac2,1", {})
        )
        for bld, info in vmac.items():
            r = info.get("Restore", {})
            url = r.get("FirmwareURL", "")
            ver = r.get("ProductVersion", "")
            if bld and url:
                by_build[bld] = {
                    "version": ver,
                    "build": bld,
                    "url": url,
                    "signed": True,
                    "source": "apple-mesu",
                }
    except Exception as exc:
        print(f"warning: Apple mesu query failed: {exc}", file=sys.stderr)

    def ver_key(item: dict):
        parts = []
        for p in item["version"].split("."):
            try:
                parts.append(int(p))
            except ValueError:
                parts.append(0)
        return (parts, item["build"])

    return sorted(by_build.values(), key=ver_key, reverse=True)


def resolve_ipsw_source(version: str | None, ipsw: str | None) -> tuple[str, dict | None]:
    if ipsw:
        return ipsw, None
    catalog = query_catalog()
    if not catalog:
        sys.exit("ipsw-tool: no IPSW entries retrieved from Apple mesu or ipsw.me")
    if not version or version == "latest":
        signed = [c for c in catalog if c.get("signed")]
        chosen = signed[0] if signed else catalog[0]
        return chosen["url"], chosen
    for c in catalog:
        if c["version"] == version or c["build"].lower() == version.lower():
            return c["url"], c
    avail = ", ".join(f"{c['version']}({c['build']})" for c in catalog[:10])
    sys.exit(f"ipsw-tool: version/build {version!r} not found (available: {avail})")


def parse_build_manifest(zr: RemoteZipReader) -> dict:
    bm = plistlib.loads(zr.read_entry("BuildManifest.plist"))
    version = bm.get("ProductVersion", "")
    build = bm.get("ProductBuildVersion", "")
    chosen_id = None
    for bi in bm.get("BuildIdentities", []):
        info = bi.get("Info", {})
        dc = str(info.get("DeviceClass", ""))
        var = str(info.get("Variant", ""))
        if dc == "vma2macosap" and "Erase" in var:
            chosen_id = bi
            break
    if chosen_id is None:
        for bi in bm.get("BuildIdentities", []):
            dc = str(bi.get("Info", {}).get("DeviceClass", ""))
            if "vma2" in dc:
                chosen_id = bi
                break
    if chosen_id is None:
        sys.exit("ipsw-tool: no vma2 BuildIdentity found in BuildManifest.plist")

    manifest = chosen_id.get("Manifest", {})
    wanted = {
        "os": "OS",
        "cryptex_os": "Cryptex1,SystemOS",
        "cryptex_app": "Cryptex1,AppOS",
        "kernelcache": "KernelCache",
        "trustcache": "StaticTrustCache",
    }
    components: dict[str, dict] = {}
    for key, mkey in wanted.items():
        path = manifest.get(mkey, {}).get("Info", {}).get("Path", "")
        if not path or path not in zr.entries:
            sys.exit(f"ipsw-tool: missing manifest component {mkey} ({path!r}) in IPSW")
        e = zr.entries[path]
        components[key] = {
            "manifest_key": mkey,
            "zip_path": path,
            "compress_type": e.compress_type,
            "compress_size": e.compress_size,
            "file_size": e.file_size,
            "crc32": e.crc,
            "data_offset": zr.data_offset(path),
        }
    return {
        "version": version,
        "build": build,
        "device_class": chosen_id.get("Info", {}).get("DeviceClass", ""),
        "variant": chosen_id.get("Info", {}).get("Variant", ""),
        "source": zr.source,
        "components": components,
    }


def extract_trst_payload(im4p: bytes) -> bytes:
    """Extract raw trustcache v1/v2 payload from an IM4P ('trst') container."""
    i = im4p.find(b"trst")
    if i < 0:
        raise RuntimeError("no 'trst' tag found in StaticTrustCache IM4P")
    j = im4p.find(b"\x04", i + 7)
    if j < 0:
        raise RuntimeError("no OCTET STRING found after 'trst' tag")
    n = im4p[j + 1]
    if n & 0x80:
        k = n & 0x7F
        length = int.from_bytes(im4p[j + 2:j + 2 + k], "big")
        start = j + 2 + k
    else:
        length = n
        start = j + 2
    payload = im4p[start:start + length]
    version, count = struct.unpack_from("<I", payload, 0)[0], struct.unpack_from("<I", payload, 20)[0]
    expected_len = 24 + count * (24 if version == 2 else 22)
    if version not in (1, 2) or len(payload) < expected_len:
        raise RuntimeError(f"unexpected trustcache payload: v{version}, count={count}, len={len(payload)}")
    return payload


def run_ipsw_tool(ipsw_args: list[str], mount_dir: Path) -> str:
    """Run `ipsw` either directly on host or in the BUILD_IMAGE container, mounting mount_dir at /work."""
    host_ipsw = shutil.which("ipsw")
    if host_ipsw:
        cmd = [host_ipsw, *ipsw_args]
        res = subprocess.run(cmd, cwd=str(mount_dir), check=True, capture_output=True, text=True)
        return res.stdout
    docker_image = conf("BUILD_IMAGE")["BUILD_IMAGE"]
    if not docker_image:
        sys.exit("ipsw-tool: blacktop's ipsw is not in PATH and /etc/xnulinux.conf names no BUILD_IMAGE that has it")
    cmd = [
        "docker", "run", "--rm",
        "-u", f"{os.getuid()}:{os.getgid()}",
        "-v", f"{mount_dir.resolve()}:/work",
        "-w", "/work",
        docker_image,
        "ipsw", *ipsw_args,
    ]
    res = subprocess.run(cmd, check=True, capture_output=True, text=True)
    return res.stdout


def download_zip_component(zr: RemoteZipReader, comp: dict, dst: Path) -> None:
    """Download/extract a ZIP entry with resumable HTTP Range for stored entries."""
    expected_size = comp["file_size"]
    if dst.is_file() and dst.stat().st_size == expected_size:
        print(f"  [cached] {dst.name} ({expected_size / 1048576:.1f} MiB)")
        return

    doff = comp["data_offset"]
    csize = comp["compress_size"]
    ctype = comp["compress_type"]
    part = dst.with_name(dst.name + ".part")
    dst.parent.mkdir(parents=True, exist_ok=True)

    if not zr.is_remote:
        assert zr._fp is not None
        zr._fp.seek(doff)
        if ctype == 0:
            rem = csize
            with open(part, "wb") as out:
                while rem > 0:
                    buf = zr._fp.read(min(8 * 1024 * 1024, rem))
                    if not buf:
                        break
                    out.write(buf)
                    rem -= len(buf)
        elif ctype == 8:
            decomp = zlib.decompressobj(-15)
            rem = csize
            with open(part, "wb") as out:
                while rem > 0:
                    buf = zr._fp.read(min(4 * 1024 * 1024, rem))
                    if not buf:
                        break
                    out.write(decomp.decompress(buf))
                    rem -= len(buf)
                out.write(decomp.flush())
        else:
            raise RuntimeError(f"Unsupported compression {ctype}")
        if part.stat().st_size != expected_size:
            raise RuntimeError(f"Extracted size mismatch for {dst.name}: {part.stat().st_size} != {expected_size}")
        part.replace(dst)
        return

    if ctype == 0:
        # Stored entry: direct byte-exact HTTP Range download via curl with full resume support
        existing = part.stat().st_size if part.exists() else 0
        if existing > expected_size:
            part.unlink()
            existing = 0
        if existing < expected_size:
            r_start = doff + existing
            r_end = doff + expected_size - 1
            mode = "ab" if existing > 0 else "wb"
            verb = f"resuming from {existing / 1048576:.1f} MiB" if existing > 0 else "downloading"
            print(f"  [{verb}] {comp['zip_path']} -> {dst.name} ({expected_size / 1048576:.1f} MiB)", flush=True)
            cmd = [
                "curl", "-L", "--fail", "--retry", "5", "--retry-delay", "3",
                "--connect-timeout", "30",
                "-r", f"{r_start}-{r_end}",
                "-A", "xnulinux-ipsw-tool/1.0",
                zr.source,
            ]
            with open(part, mode) as out:
                proc = subprocess.run(cmd, stdout=out)
            if proc.returncode != 0:
                raise RuntimeError(f"curl failed (rc={proc.returncode}) downloading {comp['zip_path']}")
        got = part.stat().st_size
        if got != expected_size:
            raise RuntimeError(f"Download size mismatch for {dst.name}: got {got}, expected {expected_size}")
        part.replace(dst)
        return

    if ctype == 8:
        # Deflate entry (e.g. 52 MiB AppOS.dmg): stream compressed HTTP Range through zlib
        print(f"  [streaming deflate] {comp['zip_path']} -> {dst.name} ({expected_size / 1048576:.1f} MiB)", flush=True)
        r_start = doff
        r_end = doff + csize - 1
        cmd = [
            "curl", "-sSL", "--fail", "--retry", "5", "--retry-delay", "3",
            "--connect-timeout", "30",
            "-r", f"{r_start}-{r_end}",
            "-A", "xnulinux-ipsw-tool/1.0",
            zr.source,
        ]
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE)
        assert proc.stdout is not None
        decomp = zlib.decompressobj(-15)
        crc = 0
        total = 0
        try:
            with open(part, "wb") as out:
                while True:
                    chunk = proc.stdout.read(1024 * 1024)
                    if not chunk:
                        break
                    dec = decomp.decompress(chunk)
                    if dec:
                        out.write(dec)
                        crc = zlib.crc32(dec, crc)
                        total += len(dec)
                tail = decomp.flush()
                if tail:
                    out.write(tail)
                    crc = zlib.crc32(tail, crc)
                    total += len(tail)
            rc = proc.wait()
            if rc != 0:
                raise RuntimeError(f"curl failed (rc={rc}) streaming {comp['zip_path']}")
            if total != expected_size:
                raise RuntimeError(f"Inflated size mismatch for {dst.name}: {total} != {expected_size}")
            if (crc & 0xFFFFFFFF) != comp["crc32"]:
                raise RuntimeError(f"CRC32 mismatch for {dst.name}")
        except Exception:
            proc.kill()
            if part.exists():
                part.unlink()
            raise
        part.replace(dst)
        return

    raise RuntimeError(f"Unsupported ZIP compression method {ctype}")


def decrypt_aea_dmg(aea_path: Path, out_dmg: Path, key_path: Path) -> None:
    if out_dmg.is_file() and out_dmg.stat().st_size > 0:
        print(f"  [cached] {out_dmg.name} ({out_dmg.stat().st_size / 1048576:.1f} MiB)")
        return
    work_dir = aea_path.parent
    # 1. Fetch/cache symmetric key via `ipsw fw aea -k`
    if key_path.is_file() and key_path.read_text().strip():
        key_val = key_path.read_text().strip()
    else:
        print(f"  [aea key] fetching FCS key for {aea_path.name}...", flush=True)
        out = run_ipsw_tool(["fw", "aea", "-k", aea_path.name], work_dir)
        key_val = ""
        for line in out.splitlines():
            line = line.strip()
            if line.startswith("base64:"):
                key_val = line
                break
        if not key_val:
            raise RuntimeError(f"Failed to retrieve AEA key for {aea_path.name}: {out!r}")
        key_path.write_text(key_val + "\n")

    # 2. Decrypt AEA -> DMG into a dedicated subdir to capture output filename cleanly
    dec_dir = work_dir / f".dec-{out_dmg.stem}"
    if dec_dir.exists():
        shutil.rmtree(dec_dir)
    dec_dir.mkdir(parents=True)
    try:
        print(f"  [aea decrypt] {aea_path.name} -> {out_dmg.name}...", flush=True)
        b64_key = key_val.removeprefix("base64:")
        run_ipsw_tool(["fw", "aea", "-b", b64_key, "-o", dec_dir.name, aea_path.name], work_dir)
        dmgs = list(dec_dir.glob("*.dmg"))
        if len(dmgs) != 1:
            raise RuntimeError(f"Expected 1 decrypted DMG in {dec_dir}, found {[p.name for p in dmgs]}")
        dmgs[0].replace(out_dmg)
        print(f"  [decrypted] {out_dmg.name} ({out_dmg.stat().st_size / 1048576:.1f} MiB)")
    finally:
        if dec_dir.exists():
            shutil.rmtree(dec_dir)


def write_apple_trustcache(tc_im4p: bytes, out_dir: Path) -> Path:
    apple_tc = out_dir / "trustcache-apple.bin"
    apple_tc.write_bytes(extract_trst_payload(tc_im4p))
    return apple_tc


def cmd_list(args: argparse.Namespace) -> int:
    catalog = query_catalog()
    if args.json:
        print(json.dumps(catalog, indent=2))
        return 0
    for c in catalog:
        s = "signed" if c["signed"] else "unsigned"
        print(f"{c['version']:8s}  {c['build']:8s}  {s:8s}  ({c['source']})  {c['url']}")
    return 0


def cmd_info(args: argparse.Namespace) -> int:
    src, _ = resolve_ipsw_source(args.version, args.ipsw)
    with RemoteZipReader(src) as zr:
        meta = parse_build_manifest(zr)
    print(json.dumps(meta, indent=2))
    return 0


def cmd_fetch(args: argparse.Namespace) -> int:
    src, _ = resolve_ipsw_source(args.version, args.ipsw)
    with RemoteZipReader(src) as zr:
        meta = parse_build_manifest(zr)
        out_dir = Path(args.out).resolve() if args.out else (ipsw_cache() / meta["build"])
        out_dir.mkdir(parents=True, exist_ok=True)
        (out_dir / "manifest.json").write_text(json.dumps(meta, indent=2) + "\n")
        print(f"IPSW: macOS {meta['version']} ({meta['build']}) -> {out_dir}", flush=True)

        # 1. KernelCache (extract IM4P -> raw Mach-O kernelcache.bin)
        kc_bin = out_dir / "kernelcache.bin"
        if kc_bin.is_file() and kc_bin.stat().st_size > 0:
            print(f"  [cached] kernelcache.bin ({kc_bin.stat().st_size / 1048576:.1f} MiB)")
        else:
            kc_im4p = out_dir / "kernelcache.release.vma2"
            download_zip_component(zr, meta["components"]["kernelcache"], kc_im4p)
            print("  [im4p extract] kernelcache.release.vma2 -> kernelcache.bin...", flush=True)
            run_ipsw_tool(["img4", "im4p", "extract", "-o", "kernelcache.bin", kc_im4p.name], out_dir)
            print(f"  [extracted] kernelcache.bin ({kc_bin.stat().st_size / 1048576:.1f} MiB)")

        # 2. StaticTrustCache
        write_apple_trustcache(zr.read_entry(meta["components"]["trustcache"]["zip_path"]), out_dir)

        # 3. Cryptex1,AppOS (usually unencrypted .dmg)
        app_comp = meta["components"]["cryptex_app"]
        if app_comp["zip_path"].endswith(".aea"):
            app_aea = out_dir / "cryptex_app.dmg.aea"
            download_zip_component(zr, app_comp, app_aea)
            decrypt_aea_dmg(app_aea, out_dir / "cryptex_app.dmg", out_dir / "cryptex_app.key")
        else:
            download_zip_component(zr, app_comp, out_dir / "cryptex_app.dmg")

        # 4. Cryptex1,SystemOS
        cxos_comp = meta["components"]["cryptex_os"]
        if cxos_comp["zip_path"].endswith(".aea"):
            cxos_aea = out_dir / "cryptex_os.dmg.aea"
            download_zip_component(zr, cxos_comp, cxos_aea)
            decrypt_aea_dmg(cxos_aea, out_dir / "cryptex_os.dmg", out_dir / "cryptex_os.key")
        else:
            download_zip_component(zr, cxos_comp, out_dir / "cryptex_os.dmg")

        # 5. OS root filesystem DMG
        os_comp = meta["components"]["os"]
        if os_comp["zip_path"].endswith(".aea"):
            os_aea = out_dir / "os_root.dmg.aea"
            download_zip_component(zr, os_comp, os_aea)
            decrypt_aea_dmg(os_aea, out_dir / "os_root.dmg", out_dir / "os_root.key")
        else:
            download_zip_component(zr, os_comp, out_dir / "os_root.dmg")

    print(f"Fetch complete: {out_dir}")
    return 0


def main() -> int:
    p = argparse.ArgumentParser(description="Mac-free UniversalMac IPSW inspector & extractor for xnulinux")
    sub = p.add_subparsers(dest="cmd", required=True)

    pl = sub.add_parser("list", help="List available UniversalMac IPSW versions")
    pl.add_argument("--json", action="store_true")

    pi = sub.add_parser("info", help="Inspect BuildManifest.plist of an IPSW")
    pi.add_argument("--version", help="macOS version or build (e.g. 27.2.1, 27.3, latest)")
    pi.add_argument("--ipsw", help="Direct IPSW URL or local .ipsw path")

    pf = sub.add_parser("fetch", help="Download and extract components needed for xnulinux")
    pf.add_argument("--version", help="macOS version or build (e.g. 27.2.1, 27.3, latest)")
    pf.add_argument("--ipsw", help="Direct IPSW URL or local .ipsw path")
    pf.add_argument("--out", help="Output cache directory (default: IPSW_CACHE/<BUILD>)")

    args = p.parse_args()
    return {"list": cmd_list, "info": cmd_info, "fetch": cmd_fetch}[args.cmd](args)


if __name__ == "__main__":
    raise SystemExit(main())
