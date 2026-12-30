"""Generate a bounded file delta for a canonical stored native archive."""

from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tempfile
import time

from delivery_archives import BRIDGE_ARCHIVE, NATIVE_ARCHIVE, archive_files, run_7z
from release_targets import TARGETS


MAX_UNPACKED = 256 * 1024**2
MAX_TRAILER = 4 * 1024**2
MAX_GENERATION_INPUT = (2**31 - 2 * 1024**2) // 4
CHUNK = 1024**2
ROOT_CRT = {"msvcp140.dll", "msvcp140_1.dll", "msvcp140_atomic_wait.dll",
            "vcruntime140.dll", "vcruntime140_1.dll"}
ROOT_FILES = {"krypton.exe", "krypton.VisualElementsManifest.xml", "chrome.exe",
              "chrome_proxy.exe", "chrome.VisualElementsManifest.xml"}
# Files that changed name, as the current logical path and the earlier one. The
# signed recipe names the installed file to patch, so an installation from
# before the change still gets a small patch instead of the whole file.
EARLIER_NAMES = {
    ("root", "krypton.exe"): ("root", "chrome.exe"),
    ("root", "krypton.VisualElementsManifest.xml"): ("root", "chrome.VisualElementsManifest.xml"),
    ("version", "krypton.dll"): ("version", "chrome.dll"),
    ("version", "ui_legacy.dll"): ("version", "krypton_ui.dll"),
}
PREREQUISITES = {path for target in TARGETS.values() for path in target.prerequisite_paths()}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def inventory(root, manifest):
    files = {}
    for item in json.loads(manifest.read_bytes())["files"]:
        path = item["path"]
        file = root / path
        if (path in files or not safe_path(path) or file.stat().st_size != item["size"]
                or digest(file) != item["sha256"]):
            raise ValueError(f"Package entry failed its signed inventory: {path}")
        files[path] = file
    actual = {file.relative_to(root).as_posix() for file in root.rglob("*") if file.is_file()}
    if files.keys() != actual:
        raise ValueError("Delivery archive contains entries outside its signed inventory")
    return files


def safe_path(path):
    if len(path) > 240 or not re.fullmatch(r"[A-Za-z0-9_./ -]+", path):
        return False
    for part in path.split("/"):
        stem = part.split(".", 1)[0].rstrip(" ").upper()
        if (not part or part.endswith((".", " ")) or
                re.fullmatch(r"CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9]", stem)):
            return False
    return True


def stored_members(seven_zip, archive, extracted, frames):
    """Verify that every nonempty member occupies its own contiguous Copy block."""
    files = archive_files(seven_zip, archive)
    paths = [item["Path"].replace("\\", "/") for item in files]
    if (len({path.casefold() for path in paths}) != len(paths) or
            any(not safe_path(path) for path in paths)):
        raise ValueError("Native archive contains duplicate or invalid file names")
    members = sorted((item for item in files if int(item["Size"])),
                     key=lambda item: int(item["Block"]))
    with archive.open("rb") as stream:
        prefix = stream.read(32)
        if len(prefix) != 32 or not prefix.startswith(b"7z\xbc\xaf\x27\x1c"):
            raise ValueError("Invalid native archive framing")
        (frames / "frame-start.bin").write_bytes(prefix)
        for index, item in enumerate(members):
            path = item["Path"].replace("\\", "/")
            file = extracted / path
            if (int(item["Block"]) != index or item["Method"] != "Copy"
                    or int(item["Packed Size"]) != file.stat().st_size
                    or int(item["Size"]) != file.stat().st_size):
                raise ValueError(f"Native archive member is not stored: {path}")
            with file.open("rb") as member:
                for chunk in iter(lambda: member.read(CHUNK), b""):
                    if chunk != stream.read(len(chunk)):
                        raise ValueError(f"Native archive member bytes do not match: {path}")
        suffix = stream.read(MAX_TRAILER + 1)
        if not suffix or len(suffix) > MAX_TRAILER:
            raise ValueError("Invalid native archive trailer size")
        (frames / "frame-end.bin").write_bytes(suffix)
    actual = {file.relative_to(extracted).as_posix() for file in extracted.rglob("*") if file.is_file()}
    if set(paths) != actual:
        raise ValueError("Extracted native inventory differs from archive listing")
    physical = [item["Path"].replace("\\", "/") for item in members]
    empty = [item["Path"].replace("\\", "/") for item in files if not int(item["Size"])]
    return physical + empty


def logical(path, version):
    parts = PurePosixPath(path).parts
    if len(parts) < 2:
        raise ValueError("Native file has no archive root")
    return (("version", *parts[2:]) if len(parts) > 2 and parts[1] == version
            else ("root", *parts[1:]))


def base_member(members, path, version):
    """The base file to patch for a target path, or no file at all."""
    key = logical(path, version)
    return members.get(key) or members.get(EARLIER_NAMES.get(key)) or (None, None)


def installed_member(path, version):
    scope, *parts = logical(path, version)
    if scope == "version":
        return "/".join((version, *parts))
    if len(parts) == 1 and parts[0] in ROOT_CRT:
        return f"{version}/{parts[0]}"
    return parts[0] if len(parts) == 1 and parts[0] in ROOT_FILES else None


def installed_loose(path, version):
    if path in {"setup.exe", "KryptonPackage.manifest", "KryptonPackage.manifest.sig"}:
        return f"{version}/Installer/{path}"
    if path in ROOT_CRT or path == "Microsoft.WindowsAppRuntime.Bootstrap.dll":
        return f"{version}/{path}"
    return None


def operation(zucchini, deadline, bundle, index, path, target, base_path, base):
    size = target.stat().st_size
    sha256 = digest(target)
    result = {"path": path, "size": size, "sha256": sha256}
    blob = f"item-{index}.bin"
    patch = bundle / blob
    if base is not None:
        base_size = base.stat().st_size
        base_sha256 = digest(base)
        old = {"base_path": base_path, "base_size": base_size, "base_sha256": base_sha256}
        if base_size == size and base_sha256 == sha256:
            return {**result, **old, "op": "copy"}
        if 4096 <= min(size, base_size) and max(size, base_size) < MAX_GENERATION_INPUT:
            raw = [] if target.suffix.lower() in (".exe", ".dll") else ["-raw"]
            check = bundle.parent / f"verified-{index}.bin"
            try:
                subprocess.run([zucchini, "-gen", base, target, patch, *raw], check=True,
                               timeout=max(0.01, deadline - time.monotonic()))
                if patch.stat().st_size < size:
                    subprocess.run([zucchini, "-apply", base, patch, check], check=True,
                                   timeout=max(0.01, deadline - time.monotonic()))
                    if check.stat().st_size != size or digest(check) != sha256:
                        raise ValueError(f"Delta result does not match target: {path}")
                    return {**result, **old, "op": "patch", "blob": blob}
            except subprocess.CalledProcessError:
                pass  # The exact file bytes remain a valid replacement.
            finally:
                check.unlink(missing_ok=True)
    shutil.copyfile(target, patch)
    return {**result, "op": "replace", "blob": blob}


def create_content_delta(base, target, destination, zucchini, *, seven_zip="7z",
                         timeout=900):
    deadline = time.monotonic() + timeout
    with tempfile.TemporaryDirectory(prefix="content-delta-", dir=destination.parent.parent) as work:
        workspace = Path(work)
        bundle = workspace / "bundle"
        bundle.mkdir()
        packages = []
        for name, package in (("base", base), ("target", target)):
            unpacked = workspace / name
            unpacked.mkdir()
            archive = Path(package["archive"])
            manifest = Path(package["manifest"])
            if digest(archive) != package["archive_sha256"]:
                raise ValueError("Content delta input archive hash mismatch")
            run_7z(seven_zip, unpacked, "x", "-y", archive)
            outer = inventory(unpacked, manifest)
            archive_names = outer.keys() & {NATIVE_ARCHIVE, BRIDGE_ARCHIVE}
            if len(archive_names) != 1 or name == "target" and NATIVE_ARCHIVE not in archive_names:
                raise ValueError("Content delta input has an unexpected native archive")
            native = outer.pop(archive_names.pop())
            if name == "target":
                stored = target["stored_target"]
                native = Path(stored["archive"])
                stored_files = json.loads(Path(stored["manifest"]).read_bytes())["files"]
                stored_entry = next(item for item in stored_files if item["path"] == NATIVE_ARCHIVE)
                if native.stat().st_size != stored_entry["size"] or digest(native) != stored_entry["sha256"]:
                    raise ValueError("Stored delta target differs from its signed inventory")
            inner = workspace / f"{name}-inner"
            inner.mkdir()
            run_7z(seven_zip, inner, "x", "-y", native)
            packages.append((outer, inner, native))
        (base_outer, base_inner, base_native), (target_outer, target_inner, target_native) = packages
        ordering = stored_members(seven_zip, target_native, target_inner, bundle)
        base_members = {}
        installed_paths = {}
        for file in base_inner.rglob("*"):
            if file.is_file():
                path = file.relative_to(base_inner).as_posix()
                key = logical(path, base["browser_version"])
                if key in base_members or not safe_path(path):
                    raise ValueError("Duplicate or unsafe logical base member")
                installed = installed_member(path, base["browser_version"])
                if installed is not None:
                    source = "member/" + path
                    base_members[key] = source, file
                    installed_paths[source] = installed
        jobs = [(path, target_inner / path,
                 *base_member(base_members, path, target["browser_version"]))
                for path in ordering]
        for path, file in target_outer.items():
            if path in PREREQUISITES:
                continue
            source = "loose/" + path
            installed = installed_loose(path, base["browser_version"])
            if installed is not None:
                installed_paths[source] = installed
            jobs.append((path, file, source, base_outer.get(path) if installed else None))
        with ThreadPoolExecutor(max_workers=8) as pool:
            futures = [pool.submit(operation, zucchini, deadline, bundle, index, *job)
                       for index, job in enumerate(jobs)]
            operations = [future.result() for future in futures]
        signed_sources = {}
        signed_paths = {}
        for entry in operations:
            if entry["op"] == "replace":
                continue
            source = entry["base_path"]
            installed = installed_paths[source]
            if not safe_path(source) or not safe_path(installed):
                raise ValueError(f"Unsafe signed installed-file mapping: {source} -> {installed}")
            identity = (entry["base_size"], entry["base_sha256"])
            if signed_paths.setdefault(installed.casefold(), identity) != identity:
                raise ValueError(f"Installed file alias has conflicting bytes: {installed}")
            signed_sources[source] = {"source": source, "path": installed,
                                      "size": identity[0], "sha256": identity[1]}
        recipe = {"schema": 1, "members": operations[:len(ordering)],
                  "loose": operations[len(ordering):]}
        (bundle / "recipe.json").write_text(json.dumps(recipe, separators=(",", ":")), encoding="utf-8")
        unpacked_bytes = sum(file.stat().st_size for file in bundle.iterdir())
        if not 0 < unpacked_bytes <= MAX_UNPACKED:
            raise ValueError("Content delta exceeds its unpacked byte limit")
        staged = workspace / "content.delta"
        run_7z(seven_zip, bundle, "a", "-t7z", "-mx=9", "-mf=off", "-ms=on", "-mmt=4",
               "-y", staged, ".")
        run_7z(seven_zip, bundle, "t", staged)
        os.replace(staged, destination)
        return unpacked_bytes, [signed_sources[key] for key in sorted(signed_sources)]
