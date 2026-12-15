import gzip
import io
import lzma
import os
from pathlib import Path
import subprocess
import tarfile

def add_file(tar, name, data):
    info = tarfile.TarInfo(name)
    info.uname = info.gname = "root"
    info.size = len(data)
    tar.addfile(info, io.BytesIO(data))

def disable_getty(inittab):
    return "".join(
        "# " + line if "/sbin/getty" in line and not line.lstrip().startswith("#") else line
        for line in inittab.decode().splitlines(keepends=True)
    ).encode()

server = "https://images.linuxcontainers.org"
release = os.environ["ALPINE_RELEASE"]
index = subprocess.check_output(["curl", "-fsSL", server + "/meta/1.0/index-system"], text=True)
images = [
    (fields[4], fields[5].strip("/"))
    for fields in (line.split(";") for line in index.splitlines())
    if fields[:4] == ["alpine", release, "arm64", "default"]
]
if not images:
    raise SystemExit(f"No Alpine {release} arm64/default image in the Linux Containers index")
serial, directory = max(images)
print(f"Alpine {release} arm64/default {serial}", flush=True)
archive = Path(os.environ["DERIVED_FILE_DIR"]) / f"alpine-{release}-{serial}.tar.xz"
if not archive.exists():
    download = archive.with_suffix(".download")
    subprocess.run(["curl", "-fsSL", f"{server}/{directory}/rootfs.tar.xz", "-o", download], check=True)
    download.replace(archive)

with lzma.open(archive) as source, \
        tarfile.open(fileobj=source, mode="r|") as src_tar, \
        gzip.open(os.environ["SCRIPT_OUTPUT_FILE_0"], "wb", compresslevel=1) as gz_out, \
        tarfile.open(fileobj=gz_out, mode="w|", format=tarfile.PAX_FORMAT) as dst_tar:
    for member in src_tar:
        name = member.name.removeprefix("./")
        if name == "etc/runlevels/default/networking":
            continue
        if member.isfile():
            data = src_tar.extractfile(member).read()
            if name == "etc/inittab":
                data = disable_getty(data)
                member.size = len(data)
            dst_tar.addfile(member, io.BytesIO(data))
        else:
            dst_tar.addfile(member)

    ish = tarfile.TarInfo("ish")
    ish.type = tarfile.DIRTYPE
    ish.mode = 0o755
    ish.uname = ish.gname = "root"
    dst_tar.addfile(ish)
    add_file(dst_tar, "ish/version", f"{os.environ['CURRENT_PROJECT_VERSION']}\n".encode())
    apk_version = int(os.environ["ALPINE_RELEASE_MAJOR"]) * 10000 + int(os.environ["ALPINE_RELEASE_MINOR"]) * 100
    add_file(dst_tar, "ish/apk-version", f"{apk_version}\n".encode())
