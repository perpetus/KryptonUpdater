"""Stage a Chromium browser distribution and its verified offline payload."""

import argparse
import configparser
import ctypes
from ctypes import wintypes
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess

from delivery_archives import NATIVE_ARCHIVE, write_bridge, write_delivery, write_native_archive, write_stored_target
from release_signing import add_key_arguments, read_signing_key, signature
from release_targets import TARGETS, add_processor_argument
from runtime_fonts import FONT_FILES, verify_fonts



def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def file_version(path, *, product=False):
    version = ctypes.WinDLL("version", use_last_error=True)
    size = version.GetFileVersionInfoSizeW(str(path), None)
    if not size:
        raise ctypes.WinError(ctypes.get_last_error())
    data = ctypes.create_string_buffer(size)
    if not version.GetFileVersionInfoW(str(path), 0, size, data):
        raise ctypes.WinError(ctypes.get_last_error())
    block, length = ctypes.c_void_p(), wintypes.UINT()
    if not version.VerQueryValueW(data, "\\", ctypes.byref(block), ctypes.byref(length)):
        raise ctypes.WinError(ctypes.get_last_error())
    values = ctypes.cast(block, ctypes.POINTER(wintypes.DWORD))
    index = 4 if product else 2
    return ".".join(map(str, (values[index] >> 16, values[index] & 65535,
                             values[index + 1] >> 16, values[index + 1] & 65535)))


def imports(path):
    """Read PE imports without loading or running any browser executable."""
    data = path.read_bytes()
    if data[:2] != b"MZ":
        return []
    pe = struct.unpack_from("<I", data, 60)[0]
    count = struct.unpack_from("<H", data, pe + 6)[0]
    optional_size = struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    is_64 = struct.unpack_from("<H", data, optional)[0] == 0x20B
    directories = optional + (112 if is_64 else 96)
    sections = optional + optional_size

    def offset(rva):
        for index in range(count):
            size, address, raw_size, raw = struct.unpack_from("<IIII", data, sections + 40 * index + 8)
            if address <= rva < address + max(size, raw_size):
                return raw + rva - address
        raise ValueError(f"Unmapped PE address in {path.name}")

    names = []
    for directory, stride, name_field in ((1, 20, 12), (13, 32, 4)):
        rva = struct.unpack_from("<I", data, directories + directory * 8)[0]
        if not rva:
            continue
        cursor = offset(rva)
        while any(data[cursor:cursor + stride]):
            name_rva = struct.unpack_from("<I", data, cursor + name_field)[0]
            start = offset(name_rva)
            names.append(data[start:data.index(b"\0", start)].decode("ascii"))
            cursor += stride
    return names


def extract_resource(executable, resource_id, destination):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.LoadLibraryExW.argtypes = (wintypes.LPCWSTR, wintypes.HANDLE, wintypes.DWORD)
    kernel.LoadLibraryExW.restype = wintypes.HMODULE
    kernel.FindResourceW.argtypes = (wintypes.HMODULE, ctypes.c_void_p, ctypes.c_void_p)
    kernel.FindResourceW.restype = wintypes.HRSRC
    kernel.LoadResource.argtypes = (wintypes.HMODULE, wintypes.HRSRC)
    kernel.LoadResource.restype = wintypes.HGLOBAL
    kernel.LockResource.argtypes = (wintypes.HGLOBAL,)
    kernel.LockResource.restype = ctypes.c_void_p
    kernel.SizeofResource.argtypes = (wintypes.HMODULE, wintypes.HRSRC)
    kernel.SizeofResource.restype = wintypes.DWORD
    kernel.FreeLibrary.argtypes = (wintypes.HMODULE,)
    module = kernel.LoadLibraryExW(str(executable), None, 0x22)
    if not module:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        resource = kernel.FindResourceW(module, ctypes.c_void_p(resource_id), ctypes.c_void_p(10))
        if not resource:
            raise ctypes.WinError(ctypes.get_last_error())
        size = kernel.SizeofResource(module, resource)
        pointer = kernel.LockResource(kernel.LoadResource(module, resource))
        if not pointer or not size:
            raise ValueError(f"Empty embedded resource {resource_id}")
        with destination.open("wb") as stream:
            for position in range(0, size, 8 * 1024 * 1024):
                stream.write(ctypes.string_at(pointer + position, min(size - position, 8 * 1024 * 1024)))
    finally:
        kernel.FreeLibrary(module)


def stage(args):
    hosted_key = read_signing_key(args.signing_key_stdin)
    target = TARGETS[args.processor]
    browser = args.browser_dir.resolve(strict=True)
    work = args.work_dir.resolve(strict=True)
    browser_version = file_version(browser / "krypton.exe")
    engine_version = file_version(browser / "krypton.exe", product=True)
    for name in ("krypton.dll", "setup.exe"):
        path = browser / name
        if file_version(path) != browser_version:
            raise ValueError(f"{name} must carry browser file version {browser_version}")
        if file_version(path, product=True) != engine_version:
            raise ValueError(f"{name} must carry browser engine version {engine_version}")
    runtime_loader = "Microsoft.WindowsAppRuntime.Bootstrap.dll"
    target.require_programs(
        *(browser / name for name in ("krypton.exe", "krypton.dll", "setup.exe",
                                      runtime_loader, *target.interfaces)),
        args.updater, args.uninstaller)
    payload = work / "payload"
    payload.mkdir()
    source = work / "chromium-payload"
    chrome = source / "Helium-bin"
    chrome.mkdir(parents=True)
    for helper in (args.updater, args.uninstaller):
        if file_version(helper.resolve(strict=True)) != browser_version:
            raise ValueError(f"{helper.name} must carry browser file version {browser_version}")
    version = chrome / browser_version
    distribution = browser.parents[1] / "chrome/installer/mini_installer/chrome.release"
    rules = configparser.ConfigParser(interpolation=None, strict=False)
    rules.optionxform = str
    rules.read(distribution, encoding="utf-8")
    if not rules.sections():
        raise ValueError(f"Missing Chromium distribution manifest: {distribution}")

    def copy(src, destination):
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, destination)

    for section in rules.sections():
        for pattern, folder in rules.items(section):
            if pattern.lower() in ("winsparkle.dll", "helium_update_helper.exe"):
                continue
            if pattern.lower().endswith((".pdb", ".lib", ".exp", ".obj")):
                continue
            folder = folder.replace("%(VersionDir)s", browser_version)
            folder = folder.replace("%(ChromeDir)s", "").replace("\\", "/").strip("/")
            relative = Path(folder)
            if relative.is_absolute() or ".." in relative.parts:
                raise ValueError(f"Unsafe distribution target: {folder}")
            glob = f"{browser_version}.manifest" if pattern == "*.*.*.*.manifest" else pattern
            for item in browser.glob(glob.replace("\\", "/")):
                if item.is_file():
                    copy(item, chrome / relative / item.name)

    # Preserve the installer extension inventory when the distribution rules
    # omit the default manifest.
    extensions = version / "Extensions/external_extensions.json"
    default_extensions = (browser.parents[1]
                          / "chrome/browser/extensions/default_extensions/external_extensions.json")
    if not extensions.is_file() and default_extensions.is_file():
        copy(default_extensions, extensions)
    # The browser loads one interface and offers the others in Settings, so all
    # that exist for this processor ship.
    for name in (*target.interfaces, runtime_loader):
        copy(browser / name, version / name)
    verify_fonts(browser)
    for name in FONT_FILES:
        copy(browser / name, version / name)
    verify_fonts(version)
    # The browser loads these libraries by path, so PE import scanning cannot
    # discover them. Native setup moves the version directory as a unit.
    for binaries, components in (
        (("krypton_translate.dll",), ("krypton_bergamot",)),
        (("krypton_speech.dll", "onnxruntime.dll"),
         ("krypton_moonshine", "krypton_onnxruntime")),
    ):
        if not any((browser / name).is_file() for name in binaries):
            continue
        for name in binaries:
            copy(browser / name, version / name)
        for component in components:
            notices = browser.parents[1] / "third_party" / component
            if not (notices / "LICENSE").is_file():
                raise ValueError(f"Missing distribution notices for {component}")
            for pattern in ("LICENSE", "README.chromium", "ThirdPartyNotices.txt",
                            "Privacy.md", "notices/*/LICENSE", "notices/*/README.chromium"):
                for item in sorted(notices.glob(pattern)):
                    if item.is_file():
                        copy(item, version / "Installer/Licenses" / component / item.relative_to(notices))
    for pattern in ("msvcp*.dll", "vcruntime*.dll", "concrt*.dll"):
        for item in browser.glob(pattern):
            copy(item, version / item.name)
            copy(item, chrome / item.name)
            copy(item, payload / item.name)

    # Resolve local non-system imports into the version directory, using the
    # browser's own distribution rules for the normal root/version split.
    queue = list(chrome.rglob("*.exe")) + list(chrome.rglob("*.dll"))
    scanned = set()
    while queue:
        binary = queue.pop()
        if binary.name.lower() in scanned:
            continue
        scanned.add(binary.name.lower())
        for name in imports(binary):
            if name.lower() in ("winsparkle.dll", "helium_update_helper.exe"):
                raise ValueError("A browser binary still imports the retired updater")
            item = browser / name
            if item.is_file() and not (version / name).exists():
                copy(item, version / name)
                queue.append(version / name)

    for item in (chrome / "krypton.exe", version / "krypton.dll",
                 version / "chrome_elf.dll", version / f"{browser_version}.manifest",
                 version / "resources.pak", version / "icudtl.dat"):
        if not item.is_file():
            raise ValueError(f"Required native browser file is missing: {item}")
    if not any((version / "Locales").glob("*.pak")):
        raise ValueError("Browser locale packs are missing")

    copy(args.updater.resolve(strict=True), version / "Installer/KryptonUpdater.exe")
    copy(args.uninstaller.resolve(strict=True), version / "Installer/KryptonUninstaller.exe")
    for notice in (Path(__file__).resolve().parents[1] / "licenses").glob("*"):
        if notice.is_file():
            copy(notice, version / "Installer/Licenses" / notice.name)
    rs = args.krypton_rs_dir.resolve(strict=True)
    rs_licenses = version / "Installer/Licenses/KryptonRS"
    exact_notices = (
        "LICENSE", "THIRD_PARTY_NOTICES.md", "licenses/rust-crates.txt",
        "design/symbols.NOTICE", "assets/icons/browsers/NOTICE.md",
        "third_party/gpui/LICENSE",
    )
    for relative in exact_notices:
        copy(rs / relative, rs_licenses / relative)
    for pattern in ("licenses/*", "assets/icons/packs/*/LICENSE",
                    "assets/icons/onboarding/licenses/*", "assets/fonts/*/OFL.txt"):
        notices = sorted(path for path in rs.glob(pattern) if path.is_file())
        if not notices:
            raise ValueError(f"Missing KryptonRS notices: {pattern}")
        for notice in notices:
            copy(notice, rs_licenses / notice.relative_to(rs))
    for helper in (args.updater, args.uninstaller):
        signature("sign", helper, args.key_path, hosted_key)
        copy(Path(str(helper) + ".sig"), version / "Installer" / (helper.name + ".sig"))
    copy(browser / "setup.exe", payload / "setup.exe")
    (version / "Installer/KryptonPackage.manifest").write_text(
        f"[Package]\nVersion={browser_version}\nEngineVersion={engine_version}\nSetupSha256={digest(payload / 'setup.exe')}\n",
        encoding="ascii")
    marker = version / "Installer/KryptonPackage.manifest"
    signature("sign", marker, args.key_path, hosted_key)
    copy(marker, payload / marker.name)
    copy(Path(str(marker) + ".sig"), payload / (marker.name + ".sig"))
    license_file = browser.parents[1] / "LICENSE"
    if license_file.is_file():
        copy(license_file, version / "LICENSE.txt")

    runtime_files = [{"path": item.relative_to(chrome).as_posix(),
                      "sha256": digest(item), "size": item.stat().st_size}
                     for item in sorted(chrome.rglob("*")) if item.is_file()]
    (work / "chromium-files.manifest.json").write_text(
        json.dumps({"version": browser_version, "files": runtime_files}, indent=2), encoding="utf-8")
    # Store the already-compressed native payload in the delivery archive.
    write_native_archive(args.seven_zip, source, payload / NATIVE_ARCHIVE,
                         stored_resource=f"Helium-bin/{browser_version}/resources.pak")
    (payload / "chromium-install.manifest").write_text(
        f"[Chromium]\nBrowserVersion={browser_version}\n", encoding="ascii")

    # The baseline setup can probe the browser framework before launching the
    # AVX2-compiled native setup, without loading or running the browser itself.
    copy(browser / runtime_loader, payload / runtime_loader)
    for name in ("requirements.manifest",
                 *(pin["filename"] for pin in target.pinned_prerequisites())):
        copy(args.prerequisites_dir / name, payload / "prerequisites" / name)

    # The updater can't undo the filter that 7-Zip picks for ARM programs.
    result = write_delivery(args.seven_zip, work, payload, browser_version,
                            len(runtime_files), digest, args.key_path, hosted_key,
                            filters=target.processor == "x64")
    if args.stored_delta_target:
        result["stored_target"] = write_stored_target(
            args.seven_zip, work, source, result, digest, args.key_path, hosted_key)
        (work / "package.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
    if args.bridge:
        if not target.has_bridge:
            raise ValueError(f"No installation for {target.processor} needs the legacy archive")
        write_bridge(args.seven_zip, work, source, payload, browser_version,
                     len(runtime_files), digest, args.key_path, hosted_key)
    print(json.dumps(result))


def main():
    parser = argparse.ArgumentParser()
    commands = parser.add_subparsers(dest="command", required=True)
    staging = commands.add_parser("stage")
    for name in ("browser-dir", "work-dir", "uninstaller", "updater", "prerequisites-dir",
                 "krypton-rs-dir"):
        staging.add_argument("--" + name, type=Path, required=True)
    add_processor_argument(staging)
    staging.add_argument("--seven-zip", default="7z")
    staging.add_argument("--bridge", action="store_true",
                         help="Also build the one-time legacy delivery archive")
    staging.add_argument("--stored-delta-target", action="store_true",
                         help="Prepare a signed stored native archive for delta reconstruction")
    add_key_arguments(staging)
    verification = commands.add_parser("verify-embedded")
    verification.add_argument("--installer", type=Path, required=True)
    verification.add_argument("--package-json", type=Path, required=True)
    web = commands.add_parser("verify-web")
    web.add_argument("--installer", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "stage":
        stage(args)
    elif args.command == "verify-web":
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.LoadLibraryExW.argtypes = [wintypes.LPCWSTR, wintypes.HANDLE, wintypes.DWORD]
        kernel.LoadLibraryExW.restype = wintypes.HMODULE
        kernel.FindResourceW.argtypes = [wintypes.HMODULE, ctypes.c_void_p, ctypes.c_void_p]
        kernel.FindResourceW.restype = wintypes.HANDLE
        kernel.FreeLibrary.argtypes = [wintypes.HMODULE]
        module = kernel.LoadLibraryExW(str(args.installer.resolve(strict=True)), None, 0x22)
        if not module:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            if any(kernel.FindResourceW(module, identifier, 10) for identifier in (101, 105, 106)):
                raise ValueError("The web installer must not contain offline payload resources")
            if not kernel.FindResourceW(module, 103, 10):
                raise ValueError("The web installer is missing its setup UI resources")
        finally:
            kernel.FreeLibrary(module)
        print(f"Verified payload-free web installer: {args.installer}")
    else:
        metadata = json.loads(args.package_json.read_text(encoding="utf-8"))
        archive = args.package_json.parent / "embedded.7z"
        extract_resource(args.installer.resolve(strict=True), 101, archive)
        manifest = Path(str(archive) + ".manifest.json")
        extract_resource(args.installer.resolve(strict=True), 105, manifest)
        signature = Path(str(manifest) + ".sig")
        extract_resource(args.installer.resolve(strict=True), 106, signature)
        subprocess.run(["pwsh", "-NoProfile", "-File", str(Path(__file__).with_name("release-signing.ps1")),
                        "verify", "-InputFile", str(manifest), "-SignatureFile", str(signature)], check=True)
        if digest(archive) != metadata["archive_sha256"] or digest(manifest) != digest(Path(metadata["manifest"])):
            raise ValueError("Embedded installer resources do not match the verified package")
        print(str(archive))


if __name__ == "__main__":
    main()
