"""Add validated transport choices to the signed schema 2 release."""
import json
from urllib.parse import urlsplit


def valid_url(value):
    if (not isinstance(value, str) or not value.startswith("https://")
            or len(value) > 2048 or not value.isascii()
            or any(ord(char) <= 32 or ord(char) == 127 or char in "\\#" for char in value)):
        return False
    try:
        url = urlsplit(value)
        host = (url.hostname or "").rstrip(".")
        _, dot, suffix = host.rpartition(".")
        return bool(dot and suffix and suffix[0].isalpha() and "%" not in host
                    and not host.endswith(".localhost") and "@" not in url.netloc
                    and url.port in (None, 443))
    except ValueError:
        return False


def add_addresses(release, config=None):
    configured = json.loads(config.read_bytes()) if config else {}
    if not isinstance(configured, dict):
        raise ValueError("Download addresses must map asset names to URL arrays")
    prefix = f"https://github.com/{release['repository']}/releases/download/{release['tag']}"
    for asset in (release["full"], *release["deltas"]):
        name = asset["name"]
        addresses = configured.pop(name, [f"{prefix}/{name}"])
        if (not isinstance(addresses, list) or not 1 <= len(addresses) <= 16
                or not all(map(valid_url, addresses)) or len(set(addresses)) != len(addresses)):
            raise ValueError(f"Invalid HTTPS download addresses for {name}")
        asset["urls"] = addresses
    if configured:
        raise ValueError("Download addresses name assets outside this release and processor")
