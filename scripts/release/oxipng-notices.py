"""Archive the precise Cargo.lock inputs, and copy the Windows crates' original notices."""
import csv
import hashlib
from pathlib import Path, PurePosixPath
import re
import shutil
import sys
import tarfile
import tomllib


def package(lock, inventory, cache, legal, output):
    with lock.open("rb") as f:
        packages = { (p["name"], p["version"]): p for p in tomllib.load(f)["package"]
                     if p.get("source", "").startswith("registry+https://github.com/rust-lang/crates.io-index") }
    with inventory.open(encoding="utf-8-sig", newline="") as f:
        selected = {(p["Crate"], p["Version"]): p for p in csv.DictReader(f, delimiter="\t")}
    if not selected or selected.keys() - packages.keys():
        raise ValueError("The Windows crate inventory and upstream Cargo.lock disagree")
    output.mkdir()
    manifest = []
    for (name, version), entry in sorted(packages.items()):
        stem = f"{name}-{version}"
        archive = cache / f"{stem}.crate"
        with archive.open("rb") as f:
            if hashlib.file_digest(f, "sha256").hexdigest() != entry["checksum"]:
                raise ValueError(f"Cargo.lock checksum does not match {archive.name}")
        shutil.copyfile(archive, output / archive.name)
        row = selected.get((name, version))
        manifest.append((name, version, row["Usage"] if row else "other Cargo.lock entry",
                         f"https://static.crates.io/crates/{name}/{archive.name}", entry["checksum"]))
        if row is None:
            continue
        notices = 0
        with tarfile.open(archive, "r:gz") as tar:
            for m in tar:
                path = PurePosixPath(m.name)
                if (not m.isfile() or not path.parts or path.parts[0] != stem or ".." in path.parts
                        or not re.match(r"^(?:LICEN[CS]E|COPYING|COPYRIGHT|NOTICE|UNLICENSE)(?:[-_.].*)?$",
                                        path.name, re.I)):
                    continue
                to = legal.joinpath("crates", *path.parts)
                to.parent.mkdir(parents=True, exist_ok=True)
                with tar.extractfile(m) as src, to.open("wb") as dst:
                    shutil.copyfileobj(src, dst)
                notices += 1
        if not notices:
            raise ValueError(f"No upstream notices in {archive.name}")
    with (output / "sources.tsv").open("w", encoding="utf-8", newline="") as f:
        writer = csv.writer(f, delimiter="\t", lineterminator="\n")
        writer.writerow(("Crate", "Version", "Usage", "Origin", "Cargo.lock SHA256"))
        writer.writerows(manifest)
    shutil.copyfile(lock, output / "Cargo.lock")


if __name__ == "__main__":
    package(*map(Path, sys.argv[1:]))
