"""Create the signed content update and the legacy bridge pointer."""

import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import time

from content_delta import create_content_delta, digest
from release_signing import add_key_arguments, read_signing_key, signature
from release_targets import TARGETS, add_processor_argument
from update_addresses import add_addresses


REPOSITORY = "perpetus/krypton-windows"
LEGACY_METADATA = "KryptonUpdate-win-x64.json"
BRIDGE_VERSION = "0.22.6.3"


def read_json(path):
    return json.loads(path.read_bytes())


def asset(path):
    return {"name": path.name, "size": path.stat().st_size, "sha256": digest(path)}


def signed_inputs(record):
    manifest = Path(record["manifest"]).resolve(strict=True)
    archive = Path(record["archive"]).resolve(strict=True)
    signature("verify", manifest)
    if digest(archive) != record["archive_sha256"]:
        raise ValueError("Release package archive digest differs from its verified record")
    return archive, manifest


def write_metadata(directory, name, data, args, hosted_key):
    path = directory / name
    path.write_bytes((json.dumps(data, indent=2) + "\n").encode("utf-8"))
    signature("sign", path, args.key_path, hosted_key)
    signature("verify", path)
    return [name, name + ".sig"]


def metadata(schema, release, full, deltas, manifest, sequence, now):
    return {"schema": schema, "repository": REPOSITORY, "channel": "stable",
            "version": release, "tag": "v" + release, "sequence": sequence,
            "issued": now, "expires": now + 90 * 86400, "full": full,
            "deltas": deltas, "package_manifest": manifest.read_bytes().decode("utf-8"),
            "package_signature": Path(f"{manifest}.sig").read_bytes().hex()}


def create_bridge(args, first_base, now):
    bridge = read_json(args.bridge_package)
    if bridge["browser_version"] != BRIDGE_VERSION:
        raise ValueError("The permanent bridge must remain at its original version")
    archive, manifest = signed_inputs(bridge)
    full = args.output_dir / f"KryptonUpdate-bridge-{BRIDGE_VERSION}-win-x64.7z"
    shutil.copyfile(archive, full)
    files = [full.name]
    deltas = []
    if not args.without_delta:
        base_archive, _ = signed_inputs(first_base)
        base_version = first_base["browser_version"]
        base_hash = first_base["archive_sha256"]
        patch = args.output_dir / f"KryptonUpdate-bridge-{base_version}-{base_hash[:12]}-to-{BRIDGE_VERSION}-win-x64.delta"
        spec = importlib.util.spec_from_file_location("legacy_release", Path(__file__).with_name("prepare-release.py"))
        legacy = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(legacy)
        legacy.create_delta(base_archive, full, patch, args.zucchini, 900,
                            args.delta_generator)
        if patch.stat().st_size >= full.stat().st_size:
            raise ValueError("The bridge delta is larger than its full archive")
        deltas.append({**asset(patch), "algorithm": "zucchini",
                       "base_version": base_version, "base_sha256": base_hash})
        files.append(patch.name)
    return metadata(1, BRIDGE_VERSION, asset(full), deltas, manifest,
                    args.sequence - 1, now), files


def refresh_bridge(path, sequence, now):
    signature("verify", path)
    bridge = read_json(path)
    if (bridge["schema"], bridge["repository"], bridge["channel"], bridge["version"], bridge["tag"]) != (
            1, REPOSITORY, "stable", BRIDGE_VERSION, "v" + BRIDGE_VERSION):
        raise ValueError("The permanent bridge pointer has an unexpected release identity")
    if any(item["algorithm"] not in ("zucchini", "msdelta") for item in bridge["deltas"]):
        raise ValueError("The permanent bridge pointer references an unsupported delta")
    if sequence <= bridge["sequence"]:
        raise ValueError("The v1 bridge pointer sequence must advance")
    return {**bridge, "issued": now, "expires": now + 90 * 86400, "sequence": sequence}


def signed_stored_payload(package):
    staged = Path(package["stored_target"]["manifest"])
    signature("verify", staged)
    return {"manifest": staged.read_bytes().decode("utf-8"),
            "signature": Path(f"{staged}.sig").read_bytes().hex()}


def prepare_deltas(bases, package, output, zucchini, processor):
    version = package["browser_version"]
    deltas = []
    for base in bases:
        _, base_manifest = signed_inputs(base)
        identity = digest(base_manifest)
        base_version = base["browser_version"]
        name = f"KryptonUpdate-payload-{base_version}-{identity[:12]}-to-{version}-win-{processor}.delta"
        patch = output / name
        unpacked, base_files = create_content_delta(base, package, patch, zucchini)
        if patch.stat().st_size >= Path(package["archive"]).stat().st_size:
            raise ValueError("The content delta is larger than its full archive")
        deltas.append({**asset(patch), "algorithm": "zucchini-files-v1", "base_version": base_version,
                       "base_manifest_sha256": identity, "unpacked_size": unpacked,
                       "base_files": base_files})
    return sorted(deltas, key=lambda item: item["size"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_processor_argument(parser)
    parser.add_argument("--package-json", type=Path, required=True)
    parser.add_argument("--base-package-json", type=Path, action="append", default=[])
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--zucchini", type=Path, required=True)
    parser.add_argument("--delta-generator", type=Path)
    parser.add_argument("--sequence", type=int, required=True)
    parser.add_argument("--without-delta", action="store_true")
    parser.add_argument("--download-addresses", type=Path,
                        help="JSON map from this processor's asset names to HTTPS URL arrays")
    parser.add_argument("--validation-dir", type=Path,
                        help="Private output for the first release's unpublished v2 delta")
    bridge = parser.add_mutually_exclusive_group()
    bridge.add_argument("--bridge-package", type=Path)
    bridge.add_argument("--previous-bridge-metadata", type=Path)
    add_key_arguments(parser)
    args = parser.parse_args()
    target = TARGETS[args.processor]
    if target.has_bridge != bool(args.bridge_package or args.previous_bridge_metadata):
        parser.error("The legacy bridge belongs to every x64 release and to no other")
    if not 2 <= args.sequence < 2**63 or len(args.base_package_json) > 4:
        parser.error("Expected a positive signed sequence and at most four bases")
    if not args.without_delta and not args.base_package_json:
        parser.error("A signed delta base is required")
    if args.delta_generator is None:
        candidate = args.zucchini.with_name("KryptonDeltaGenerator.exe")
        if candidate.is_file():
            args.delta_generator = candidate
    if args.bridge_package and not args.without_delta and args.delta_generator is None:
        parser.error("The bridge delta requires the approved parallel generator")
    args.output_dir = args.output_dir.resolve()
    if args.validation_dir is not None:
        args.validation_dir = args.validation_dir.resolve()
        if args.validation_dir.is_relative_to(args.output_dir) or args.output_dir.is_relative_to(args.validation_dir):
            parser.error("Validation assets must be outside the upload directory")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    hosted_key = read_signing_key(args.signing_key_stdin)
    package = read_json(args.package_json)
    archive, manifest = signed_inputs(package)
    version = package["browser_version"]
    if target.has_bridge and bool(args.bridge_package) != (version == BRIDGE_VERSION):
        raise ValueError("Build a bridge package only for the original bridge release")
    now = int(time.time())
    full = args.output_dir / f"KryptonUpdate-{version}-win-{target.processor}.7z"
    shutil.copyfile(archive, full)
    files = [full.name]
    bases = [read_json(path) for path in args.base_package_json]
    deltas = []
    if version != BRIDGE_VERSION and not args.without_delta:
        deltas = prepare_deltas(bases, package, args.output_dir, args.zucchini, target.processor)
        files.extend(item["name"] for item in deltas)
    content = metadata(2, version, asset(full), deltas, manifest, args.sequence, now)
    add_addresses(content, args.download_addresses)
    # Releases that don't name their processor are for x64, like all from before ARM.
    if target.processor != "x64":
        content["processor"] = target.processor
    runtime_manifest = Path(args.package_json).parent / "chromium-files.manifest.json"
    content["installed_inventory_sha256"] = digest(runtime_manifest)
    if deltas:
        content["stored_payload"] = signed_stored_payload(package)
    entries = {item["path"]: item for item in read_json(manifest)["files"]}
    content["prerequisites"] = []
    for pin in target.pinned_prerequisites():
        path = f"prerequisites/{pin['filename']}"
        entry = entries[path]
        if entry["sha256"] != pin["sha256"]:
            raise ValueError(f"Signed prerequisite differs from the pinned download: {path}")
        content["prerequisites"].append({**entry, "url": pin["url"]})
    if args.validation_dir and version == BRIDGE_VERSION and not args.without_delta:
        args.validation_dir.mkdir(parents=True, exist_ok=False)
        validation_deltas = prepare_deltas(bases, package, args.validation_dir, args.zucchini,
                                           target.processor)
        validation = {**content, "full": dict(content["full"]),
                      "sequence": args.sequence - 1, "deltas": validation_deltas,
                      "stored_payload": signed_stored_payload(package)}
        add_addresses(validation)
        shutil.copyfile(full, args.validation_dir / full.name)
        write_metadata(args.validation_dir, target.metadata, validation, args, hosted_key)
        (args.validation_dir / "validation-only.json").write_text(json.dumps({
            "publication": "never", "reason": "No installed pre-bridge worker reads the v2 manifest",
            "assets": [item["name"] for item in validation_deltas]}, indent=2) + "\n", encoding="utf-8")
    v1 = None
    if args.bridge_package:
        v1, bridge_files = create_bridge(args, bases[0] if bases else None, now)
        files.extend(bridge_files)
    elif target.has_bridge:
        v1 = refresh_bridge(args.previous_bridge_metadata, args.sequence - 1, now)
    files.extend(write_metadata(args.output_dir, target.metadata, content, args, hosted_key))
    if v1:
        files.extend(write_metadata(args.output_dir, LEGACY_METADATA, v1, args, hosted_key))
    plan = {"repository": REPOSITORY, "tag": "v" + version, "assets": files,
            "source_package": str(args.package_json.resolve()), "sequence": args.sequence,
            "metadata": target.metadata}
    (args.output_dir / "release-assets.json").write_text(json.dumps(plan, indent=2) + "\n",
                                                        encoding="utf-8")
    print(json.dumps(plan, indent=2))


if __name__ == "__main__":
    main()
