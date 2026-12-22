"""Authenticate an extension release and prepare its immutable version directory."""
import base64
import contextlib
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import stat
import subprocess
import sys
import tarfile
import tempfile
from urllib.parse import urlsplit
import urllib.request
import uuid

# The operator's binary OpenPGP certificate (base64) and full primary fingerprint.
FIRST_PARTY_KEY = (
    "mDMEaxTFKRYJKwYBBAHaRw8BAQdAj8QNlTwDaH7py+9HocY7Ot3ZPb6PNGQ3eJlE7uYZ/f60Hk11emFp"
    "dGVuIFJlbGVhc2VzIDxnQDExeHgub3JnPoiTBBMWCgA7FiEEfv8jRowL3d63scwdk4LbW4WYpyoFAmsU"
    "xSkCGwEFCwkIBwICIgIGFQoJCAsCBBYCAwECHgcCF4AACgkQk4LbW4WYpyo2bwD+NYkvSa3874OcbTVq"
    "T0Fw+D8fbC4l0J9yCyNjuoLq5gcBALgEJXKIAyvcwJr5lvcaZGMGIgVpT8YFjjTimLwSGvUNuDMEaxTH"
    "TRYJKwYBBAHaRw8BAQdAQwC9G3CD+C62K080O7j1Q7jg1+4jyjaHEtNL+cPMCyiI7wQYFgoAIBYhBH7/"
    "I0aMC93et7HMHZOC21uFmKcqBQJrFMdNAhsCAIEJEJOC21uFmKcqdiAEGRYKAB0WIQQy/KtThFdd3af4"
    "yI+ciceOQ0fOJwUCaxTHTQAKCRCciceOQ0fOJzTPAP9VsTmZBKpdRDmPrJzjHOJV3VVXyxVghXVgUpoa"
    "Pmd7LQEAmnQnd9iggBBYX9XKwNOEJnhyU2Z8RK5B07jVNNvf4gJ0qAD/fsgsMCQ3ngsaQiF4SzsAOaeS"
    "D1zufLKyzTTOaVyzGhwA/jBPIlZJQUe5LyXbbD4JSH31zm6bWrfz6kZTRkkn9wMM"
)
FIRST_PARTY_FINGERPRINT = "7EFF23468C0BDDDEB7B1CC1D9382DB5B8598A72A"

ARCHIVE_LIMIT = 64 << 20
ENTRY_LIMIT = 32 << 20
META_LIMIT = 256 << 10
SIG_LIMIT = 32 << 10
FILE_LIMIT = 256
ID = r"[a-z0-9][a-z0-9.-]{0,63}"
COMPONENT = r"[A-Za-z0-9_][A-Za-z0-9._+-]{0,119}"
REPOSITORY = r"[A-Za-z0-9][A-Za-z0-9_-]{0,38}/[A-Za-z0-9_][A-Za-z0-9._-]{0,99}"
VERSION = r"(?:0|[1-9][0-9]{0,8})(?:\.(?:0|[1-9][0-9]{0,8})){0,3}"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def version(value):
    require(isinstance(value, str) and re.fullmatch(VERSION, value), "Invalid numeric release version")
    parts = tuple(map(int, value.split(".")))
    return parts + (0,) * (4 - len(parts))


def safe_path(path):
    return isinstance(path, str) and len(path) <= 220 and all(
        re.fullmatch(COMPONENT, part) for part in path.split("/"))


def read_file(path, limit):
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW), "rb") as stream:
        info = os.fstat(stream.fileno())
        require(stat.S_ISREG(info.st_mode), "Expected a regular release file")
        require(info.st_size <= limit, "Release file exceeds size limit")
        data = stream.read(limit + 1)
    require(0 < len(data) <= limit, "Release file is empty or exceeds size limit")
    return data


def unique_fields(pairs):
    obj = dict(pairs)
    require(len(obj) == len(pairs), "Duplicate metadata field")
    return obj


def load_metadata(raw):
    meta = json.loads(raw, object_pairs_hook=unique_fields)
    require(meta["format"] == "muzaiten-release/1" and re.fullmatch(ID, meta["id"]),
            "Invalid release format or identifier")
    version(meta["version"])
    version(meta["minimum_muzaiten"])
    require(datetime.datetime.fromisoformat(meta["published"]).tzinfo is not None,
            "Publication time requires a timezone")
    require(meta["architecture"] == platform.machine(), "Release targets a different architecture")
    require(re.fullmatch(r"[a-f0-9]{64}", meta["sha256"]), "Invalid archive digest")
    files = meta["files"]
    require(isinstance(files, dict) and 0 < len(files) <= FILE_LIMIT, "Invalid release file count")
    for path, expected in files.items():
        require(safe_path(path) and re.fullmatch(r"[a-f0-9]{64}", expected), "Invalid file path or digest")
    require(meta["id"] + ".extension.json" in files, "Missing extension manifest")
    return meta


def certificate(encoded):
    key = base64.b64decode(encoded, validate=True)
    require(0 < len(key) <= SIG_LIMIT, "Invalid publisher certificate size")
    return key


def verify(key, fingerprint, signed, signature, first_party=False):
    require(re.fullmatch(r"(?:[A-F0-9]{40}|[A-F0-9]{64})", fingerprint), "Invalid publisher fingerprint")
    with tempfile.TemporaryDirectory(prefix="muzaiten-verifier-") as home:
        root = Path(home)
        for name, data in (("trusted.gpg", key), ("metadata", signed), ("detached.sig", signature)):
            (root / name).write_bytes(data)
        result = subprocess.run(
            ["/usr/bin/gpgv", "--homedir", home, "--keyring", str(root / "trusted.gpg"),
             "--status-fd", "1", str(root / "detached.sig"), str(root / "metadata")],
            capture_output=True, stdin=subprocess.DEVNULL, timeout=10,
            env={"HOME": home, "GNUPGHOME": home, "LC_ALL": "C", "PATH": "/usr/bin"})
    rows = [line.split() for line in result.stdout.decode("ascii", "replace").splitlines()]
    valid = [r for r in rows if r[:2] == ["[GNUPG:]", "VALIDSIG"]]
    require(result.returncode == 0 and len(valid) == 1 and len(valid[0]) >= 12
            and fingerprint == valid[0][11] and valid[0][10] == "00" and valid[0][9] in ("8", "9", "10", "11")
            and not any(len(r) > 1 and r[1] in ("EXPSIG", "EXPKEYSIG", "REVKEYSIG") for r in rows),
            "Invalid OpenPGP signature for the pinned fingerprint")
    if first_party:
        require(valid[0][8] in ("22", "27"), "First-party signature requires Ed25519")


def authenticate(meta, raw, signature, prior, request, policy):
    trust = meta["trust"]
    require(trust in ("first-party", "third-party", "unsigned"), "Invalid release trust level")
    require(not prior or prior["trust"] == trust, "Release trust level changed")
    if trust == "unsigned":
        require(request["operation"] == "install" and request.get("confirm_unsigned") is True
                and not signature, "Unverified release requires a confirmed local install")
        return "", ""
    require(signature, "Detached OpenPGP signature required")
    fp = meta["fingerprint"]
    first = trust == "first-party"
    pinned_key, pinned_fp = prior.get("key"), prior.get("fingerprint")
    if first:
        require(policy["key"] and policy["fingerprint"], "First-party release key is not configured in Muzaiten")
        if prior.get("compiled_anchor") != policy["fingerprint"]:
            pinned_key, pinned_fp = policy["key"], policy["fingerprint"]

    confirmation = ""
    if pinned_fp == fp:
        encoded = pinned_key
    else:
        encoded = meta["public_key"]
        if pinned_fp:
            rotation = meta.get("rotation_signature")
            require(rotation, "Publisher key changed without a signature from the trusted key")
            verify(certificate(pinned_key), pinned_fp, certificate(encoded), base64.b64decode(rotation, validate=True), first)
            confirmation = f"WARNING: publisher key changed from {pinned_fp} to {fp}. Confirm the new fingerprint explicitly."
        else:
            confirmation = f"Approve this publisher with --confirm-key {fp}"
    verify(certificate(encoded), fp, raw, signature, first)
    if confirmation:
        require(request["operation"] != "check" and request.get("confirm_key") == fp, confirmation)
    return encoded, fp


def contents(data, meta):
    require(digest(data) == meta["sha256"], "Archive SHA-256 mismatch")
    files = {}
    offset = 0
    while offset + 512 <= len(data):
        header = data[offset:offset + 512]
        if header == bytes(512):
            break
        require(header[257:265] == b"ustar\00000", "Expected an uncompressed USTAR archive")
        entry = tarfile.TarInfo.frombuf(header, "utf-8", "strict")
        require(entry.type in (tarfile.REGTYPE, tarfile.AREGTYPE) and not entry.linkname,
                "Only regular archive files are permitted")
        require(safe_path(entry.name) and entry.name in meta["files"] and entry.name not in files,
                "Unlisted, duplicate or unsafe archive path")
        require(0 <= entry.size <= ENTRY_LIMIT, "Archive entry exceeds size limit")
        start = offset + 512
        end = start + entry.size
        require(end <= len(data), "Truncated archive entry")
        body = memoryview(data)[start:end]
        require(digest(body) == meta["files"][entry.name], "File SHA-256 mismatch")
        files[entry.name] = body
        offset = start + (entry.size + 511) // 512 * 512
    require(len(data) - offset >= 1024 and not any(memoryview(data)[offset:]), "Invalid archive terminator")
    require(files.keys() == meta["files"].keys(), "Incomplete release archive")
    return files


class ReleaseRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        url = urlsplit(newurl)
        require(url.scheme == "https" and not url.username and not url.password and url.port in (None, 443)
                and url.hostname in ("github.com", "release-assets.githubusercontent.com",
                                     "objects.githubusercontent.com"), "Refused release redirect")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def fetch(repository, name, limit, policy):
    require(re.fullmatch(REPOSITORY, repository), "Invalid GitHub release repository")
    origin = policy.get("test_origin") or "https://github.com"
    if policy.get("test_origin"):
        require(re.fullmatch(r"http://127\.0\.0\.1:[0-9]+", origin), "Invalid test loopback origin")
    url = f"{origin}/{repository}/releases/latest/download/{name}"
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), ReleaseRedirect())
    with opener.open(url, timeout=12) as response:
        data = response.read(limit + 1)
    require(0 < len(data) <= limit, "Remote release exceeds size limit or is empty")
    return data


def fsync_dir(path):
    with contextlib.ExitStack() as stack:
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        stack.callback(os.close, fd)
        os.fsync(fd)


def stage(root, meta, files, executable, receipt):
    require(root.is_absolute() and root.resolve() == root, "Unsafe managed release directory")
    parent = root / meta["id"]
    require(not parent.is_symlink(), "Unsafe managed extension directory")
    parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    with tempfile.TemporaryDirectory(dir=parent, prefix=".stage-") as tmp:
        folder = Path(tmp)
        for path, body in (files | receipt).items():
            target = folder / path
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open("xb") as f:
                f.write(body)
                os.fchmod(f.fileno(), 0o700 if path == executable else 0o600)
                f.flush()
                os.fsync(f.fileno())
        for directory, _, _ in os.walk(folder, topdown=False):
            fsync_dir(directory)
        final = parent / (meta["version"] + "-" + uuid.uuid4().hex)
        folder.rename(final)
        fsync_dir(parent)
        fsync_dir(root)
    return final.name


def release(request, policy):
    remote = request["operation"] in ("check", "download")
    records = request["records"]
    if remote:
        ext = request["id"]
        prior = records[ext]
        require(prior["trust"] != "unsigned", "Unverified extensions require a manual local install")
        repo = prior["repository"]
        stem = ext + "-" + platform.machine() + ".tar"
        raw = fetch(repo, stem + ".json", META_LIMIT, policy)
        signature = fetch(repo, stem + ".json.sig", SIG_LIMIT, policy)
    else:
        archive = Path(request["archive"])
        raw = read_file(str(archive) + ".json", META_LIMIT)
        sig = request.get("signature")
        signature = read_file(sig, SIG_LIMIT) if sig else b""
    meta = load_metadata(raw)
    ext = meta["id"]
    require(ext not in request["local"], "Extension is locally managed")
    require(not remote or ext == request["id"], "Release identifier differs from the installed extension")
    prior = records.get(ext, {})
    key, fp = authenticate(meta, raw, signature, prior, request, policy)
    highest = prior.get("highest", "0")
    current = version(meta["version"])
    require(current >= version(highest), "Release downgrade refused")
    if prior and current == version(highest):
        require(prior["highest_digest"] == digest(raw), "Conflicting metadata for the highest version")
    fields = dict(highest=meta["version"], highest_digest=digest(raw))
    host_version = re.match(VERSION, request["host_version"]).group()
    minimum = version(meta["minimum_muzaiten"])
    host = version(host_version)
    held = host < minimum or (host == minimum and request["host_version"][len(host_version):].startswith("a"))
    hold = f"Update Muzaiten to ≥ {meta['minimum_muzaiten']} first" if held else ""
    candidate = dict(version=meta["version"], hold=hold)
    if request["operation"] == "check":
        fields["available"] = candidate if current > version(prior["version"]) else {}
        return dict(id=ext, observed=fields)
    if hold and remote:
        return dict(id=ext, observed=dict(**fields, available=candidate), hold=hold)
    require(not prior or current > version(prior["version"]), "Release is already installed")
    data = fetch(repo, stem, ARCHIVE_LIMIT, policy) if remote else read_file(archive, ARCHIVE_LIMIT)
    files = contents(data, meta)
    manifest = json.loads(bytes(files[ext + ".extension.json"]), object_pairs_hook=unique_fields)
    require(manifest["id"] == ext and manifest["version"] == meta["version"], "Release and manifest disagree")
    executable = manifest["executable"]
    require(safe_path(executable) and executable in files, "Manifest executable must be a verified archive file")
    require(sum(path.endswith(".extension.json") for path in files) == 1, "Expected one extension manifest")
    repository = manifest.get("release_repository", "")
    require(not repository or re.fullmatch(REPOSITORY, repository), "Invalid GitHub release repository")
    if hold:
        if prior:
            return dict(id=ext, observed=dict(**fields, available=candidate), hold=hold)
        raise ValueError(hold)
    receipt = {".release/metadata.json": raw}
    if signature:
        receipt.update({".release/metadata.sig": signature, ".release/publisher.gpg": certificate(key)})
    directory = stage(Path(request["root"]), meta, files, executable, receipt)
    if policy.get("interrupt_version") == meta["version"]:
        os._exit(90)
    return dict(id=ext, record=dict(**fields, version=meta["version"], directory=directory,
                previous=prior.get("directory", ""), previous_digest=prior.get("installed_digest", ""),
                installed_digest=digest(raw), trust=meta["trust"], key=key, fingerprint=fp,
                repository=repository, available={}, compiled_anchor=policy["fingerprint"] if meta["trust"] == "first-party" else ""))


if __name__ == "__main__":
    try:
        # The parent selects the policy from compiled resources. IPC supplies only release choices.
        req = json.load(sys.stdin)
        policy = req.pop("policy", dict(key=FIRST_PARTY_KEY, fingerprint=FIRST_PARTY_FINGERPRINT))
        print(json.dumps(release(req, policy)))
    except Exception as error:
        print(json.dumps({"error": str(error) or "Invalid extension release"}))
