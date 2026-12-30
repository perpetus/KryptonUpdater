"""What differs between the Windows releases for each processor."""

from dataclasses import dataclass
import json
from pathlib import Path
import struct


@dataclass(frozen=True)
class ReleaseTarget:
    processor: str
    machine: int  # As PE files record it.
    interfaces: tuple
    pins: str
    # Installations from before the per-file updates exist only on x64.
    has_bridge: bool

    @property
    def metadata(self):
        """The signed update file that installed browsers ask for."""
        return f"KryptonUpdate-v2-win-{self.processor}.json"

    def pinned_prerequisites(self):
        """The Microsoft installers this release carries, from their pins."""
        pins = json.loads(Path(__file__).with_name(self.pins).read_bytes())
        return [pins[key] for key in ("windows_app_runtime", "visual_cpp") if key in pins]

    def prerequisite_paths(self):
        return [f"prerequisites/{pin['filename']}" for pin in self.pinned_prerequisites()]

    def require_programs(self, *paths):
        """Stop when a program was built for another processor."""
        for path in paths:
            with path.open("rb") as stream:
                header = stream.read(4096)
            if header[:2] != b"MZ":
                raise ValueError(f"Not a Windows program: {path}")
            offset = struct.unpack_from("<I", header, 60)[0]
            if header[offset:offset + 4] != b"PE\0\0":
                raise ValueError(f"Unexpected program header: {path}")
            if struct.unpack_from("<H", header, offset + 4)[0] != self.machine:
                raise ValueError(f"{path.name} isn't built for {self.processor}: {path}")


TARGETS = {
    target.processor: target for target in (
        ReleaseTarget("x64", 0x8664, ("ui.dll", "ui_legacy.dll"), "prerequisites.json", True),
        ReleaseTarget("arm64", 0xAA64, ("ui.dll",), "prerequisites-arm64.json", False),
    )
}


def add_processor_argument(parser):
    parser.add_argument("--processor", choices=TARGETS, default="x64")
