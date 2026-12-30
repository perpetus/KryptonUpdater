"""Build delivery archives from one signed native payload tree."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from release_signing import signature


NATIVE_ARCHIVE = "krypton.7z"
BRIDGE_ARCHIVE = "helium.7z"


def run_7z(executable, directory, *arguments):
    subprocess.run([executable, *map(str, arguments)], cwd=directory,
                   check=True, stdout=subprocess.DEVNULL)


def is_directory(item):
    """7-Zip reports directories as Folder = + or, in newer releases, a D attribute."""
    windows_attributes = item.get("Attributes", "").split(" ", 1)[0]
    return item.get("Folder") == "+" or "D" in windows_attributes


def archive_files(seven_zip, archive):
    listing = subprocess.check_output([seven_zip, "l", "-slt", "-sccUTF-8", str(archive)],
                                      encoding="utf-8")
    _, marker, body = listing.partition("----------\n")
    if not marker:
        raise ValueError("Missing archive member inventory")
    entries = [dict(line.split(" = ", 1) for line in block.splitlines() if " = " in line)
               for block in body.strip().split("\n\n")]
    files = [item for item in entries
             if "Path" in item and "Size" in item and not is_directory(item)]
    for item in files:
        item["Path"] = item["Path"].replace("\\", "/")
    if len({item["Path"].casefold() for item in files}) != len(files):
        raise ValueError("Archive contains duplicate paths")
    return files


def write_native_archive(seven_zip, source, archive, *, stored_resource=None):
    """Store canonical payload bytes or compress the non-solid bridge payload."""
    command = ["a", "-t7z", "-ms=off", "-mmt=8", "-y"]
    with tempfile.TemporaryDirectory(prefix="native-archive-", dir=archive.parent) as workspace:
        temporary = Path(workspace) / archive.name
        if stored_resource:
            run_7z(seven_zip, source, *command, "-mx=5", "-mf=off",
                   f"-x!{stored_resource}", temporary, "Helium-bin")
            run_7z(seven_zip, source, *command, "-mx=0", temporary, stored_resource)
            files = archive_files(seven_zip, temporary)
            expected = {file.relative_to(source).as_posix(): file.stat().st_size
                        for file in (source / "Helium-bin").rglob("*") if file.is_file()}
            actual = {item["Path"]: int(item["Size"]) for item in files}
            if actual != expected or stored_resource not in actual:
                raise ValueError("Bridge native archive inventory differs from its payload")
            blocks = set()
            for entry in files:
                if not int(entry["Size"]):
                    continue
                method = entry["Method"]
                block = entry["Block"]
                valid = (method == "Copy" if entry["Path"] == stored_resource else
                         re.fullmatch(r"LZMA2(?::[A-Za-z0-9]+)?", method))
                if not valid or block in blocks:
                    raise ValueError(f"Unexpected bridge codec or solid block: {entry['Path']}")
                blocks.add(block)
        else:
            run_7z(seven_zip, source, *command, "-mx=0", temporary, "Helium-bin")
        run_7z(seven_zip, source, "t", temporary)
        os.replace(temporary, archive)


def write_delivery(seven_zip, work, payload, browser_version, runtime_count,
                   digest, key_path, hosted_key, *, bridge=False, filters=True):
    install_version = ".".join(browser_version.split(".")[:3]) + "-dev." + browser_version.split(".")[3]
    files = [{"path": item.relative_to(payload).as_posix(),
              "sha256": digest(item), "size": item.stat().st_size}
             for item in sorted(payload.rglob("*")) if item.is_file()]
    archive = work / "browser.7z"
    manifest = Path(f"{archive}.manifest.json")
    manifest.write_text(json.dumps({"version": install_version, "files": files}, indent=2),
                        encoding="utf-8")
    signature("sign", manifest, key_path, hosted_key)
    command = ["a", "-t7z", "-ms=off", "-mmt=8", "-y"]
    with tempfile.TemporaryDirectory(prefix="delivery-archive-", dir=work) as workspace:
        temporary = Path(workspace) / archive.name
        native = BRIDGE_ARCHIVE if bridge else NATIVE_ARCHIVE
        run_7z(seven_zip, payload, *command, "-mx=3", *(() if filters else ("-mf=off",)),
               f"-x!{native}", temporary, ".")
        run_7z(seven_zip, payload, *command, "-mx=0", temporary, native)
        entries = {entry["Path"]: entry for entry in archive_files(seven_zip, temporary)}
        if (set(entries) != {entry["path"] for entry in files} or
                entries[native]["Method"] != "Copy"):
            raise ValueError("Delivery archive inventory or native codec mismatch")
        run_7z(seven_zip, payload, "t", temporary)
        os.replace(temporary, archive)
    result = {"browser_version": browser_version, "install_version": install_version,
              "manifest_signature": f"{manifest}.sig", "archive": str(archive),
              "manifest": str(manifest), "file_count": len(files),
              "runtime_file_count": runtime_count, "format": "chromium",
              "uncompressed_bytes": sum(item["size"] for item in files),
              "archive_bytes": archive.stat().st_size, "archive_sha256": digest(archive)}
    (work / "package.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
    return result


def verify_installed_inventory(seven_zip, source, native, work, digest):
    expected = {file.relative_to(source).as_posix(): (file.stat().st_size, digest(file))
                for file in (source / "Helium-bin").rglob("*") if file.is_file()}
    with tempfile.TemporaryDirectory(prefix="verify-native-", dir=work) as unpacked:
        root = Path(unpacked)
        run_7z(seven_zip, root, "x", "-y", native)
        files = {file.relative_to(root).as_posix(): (file.stat().st_size, digest(file))
                 for file in root.rglob("*") if file.is_file()}
        if files != expected:
            raise ValueError("Native archive installs different files than the signed inventory")


def write_stored_target(seven_zip, work, source, full, digest, key_path, hosted_key):
    """Create the delta-only native archive and bind equivalent installed files."""
    stored = work / "stored"
    stored.mkdir(exist_ok=True)
    archive = stored / NATIVE_ARCHIVE
    write_native_archive(seven_zip, source, archive)
    for native in (work / "payload" / NATIVE_ARCHIVE, archive):
        verify_installed_inventory(seven_zip, source, native, stored, digest)
    manifest = json.loads(Path(full["manifest"]).read_bytes())
    member = next(item for item in manifest["files"] if item["path"] == NATIVE_ARCHIVE)
    member.update(size=archive.stat().st_size, sha256=digest(archive))
    path = stored / "payload.manifest.json"
    path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    signature("sign", path, key_path, hosted_key)
    signature("verify", path)
    return {"archive": str(archive), "manifest": str(path)}


def write_bridge(seven_zip, work, source, payload, browser_version, runtime_count,
                 digest, key_path, hosted_key):
    """Reuse the canonical installed files, including the same signed helpers."""
    bridge = work / "bridge"
    bridge_payload = bridge / "payload"
    shutil.copytree(payload, bridge_payload, ignore=shutil.ignore_patterns(NATIVE_ARCHIVE))
    write_native_archive(seven_zip, source, bridge_payload / BRIDGE_ARCHIVE,
                         stored_resource=f"Helium-bin/{browser_version}/resources.pak")
    verify_installed_inventory(seven_zip, source, bridge_payload / BRIDGE_ARCHIVE, bridge, digest)
    return write_delivery(seven_zip, bridge, bridge_payload, browser_version,
                          runtime_count, digest, key_path, hosted_key, bridge=True)
