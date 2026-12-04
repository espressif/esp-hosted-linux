#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage DesignWare sources without modifying the cached kernel checkout."""
import hashlib
import os
from pathlib import Path
import shutil
import re
import sys
import subprocess
import tempfile

FILES = ("spi-dw-core.c", "spi-dw-dma.c", "spi-dw-mmio.c", "spi-dw.h", "internals.h")


def git(repo, *args):
    return subprocess.check_output(["git", "-C", str(repo), *args])


def kernel_version(makefile):
    fields = {}
    for name in ("VERSION", "PATCHLEVEL", "SUBLEVEL"):
        match = re.search(r"(?m)^" + name + r"\s*=\s*(\d+)\s*$", makefile)
        if not match:
            raise RuntimeError(f"Kernel Makefile lacks {name}")
        fields[name] = match.group(1)
    return ".".join(fields.values())


def check_release(makefile, release, allow_backport=False):
    version = kernel_version(makefile)
    if release:
        match = re.match(r"^\d+\.\d+\.\d+", release)
        if not match:
            raise RuntimeError(f"Unrecognized kernel release: {release}")
        if version != match.group():
            message = f"Kernel source {version} does not match {release}"
            if not allow_backport:
                raise RuntimeError(message + "; select matching sources or explicitly "
                                   "request a controller-source backport")
            print("WARNING: " + message + "; building an explicit controller-source "
                  "backport against the selected kernel headers", file=sys.stderr)


def apply_patch(stage, local_patch):
    # No fuzzy matching, partial application, or automatic reverse patches.
    # The reverse check recognizes an entire patch already present, not a
    # partially backported implementation.
    patch = local_patch.read_bytes()
    args = ["git", "apply", "--no-index", "--whitespace=nowarn", "--check"]
    forward = subprocess.run(args, cwd=stage, input=patch,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if forward.returncode == 0:
        subprocess.run(["git", "apply", "--no-index", "--whitespace=nowarn"], cwd=stage,
                       input=patch, check=True)
        return "applied"
    reverse = subprocess.run(args + ["--reverse"], cwd=stage, input=patch,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if reverse.returncode == 0:
        return "present"
    raise RuntimeError(f"Incompatible controller source for {local_patch.name}:\n"
                       + forward.stdout.decode(errors="replace"))


def main():
    cache = Path(os.environ.get("CACHE_DIR", str(Path.home() / ".cache/esp-hosted-rpi5-spi-hd"))).resolve()
    cache.mkdir(parents=True, exist_ok=True)
    source_dir = os.environ.get("SPI_DW_SOURCE_DIR")
    if source_dir:
        source = Path(source_dir).resolve()
        def read_file(name):
            return (source / name).read_bytes()
        print(f"QSPI_KERNEL_SOURCE={source}", file=sys.stderr)
    else:
        repo = cache / "linux"
        if not (repo / ".git").exists():
            raise RuntimeError(f"Kernel cache missing: {repo}; run build-rp1-quad-modules.sh first")
        base = os.environ.get("SPI_DW_BASE_REF", "HEAD")
        base_sha = git(repo, "rev-parse", "--verify", base + "^{commit}").decode().strip()
        def read_file(name):
            return git(repo, "show", f"{base_sha}:{name}")
        print(f"QSPI_KERNEL_BASE_SHA={base_sha}", file=sys.stderr)
    allow_backport = os.environ.get("SPI_DW_ALLOW_SOURCE_BACKPORT", "0")
    if allow_backport not in ("0", "1"):
        raise RuntimeError("SPI_DW_ALLOW_SOURCE_BACKPORT must be 0 or 1")
    if allow_backport == "1" and not (source_dir or os.environ.get("SPI_DW_BASE_REF")):
        raise RuntimeError("Explicit backport requires SPI_DW_SOURCE_DIR or SPI_DW_BASE_REF")
    check_release(read_file("Makefile").decode(), os.environ.get("KERNEL_RELEASE", ""),
                  allow_backport == "1")
    # There is only one supported series. Fail explicitly for obsolete
    # selectors rather than silently building a different controller.
    if os.environ.get("SPI_DW_SERIES", "mainline") != "mainline":
        raise RuntimeError("Only the upstream-derived SPI-DW series is supported")
    patch_dir = Path(__file__).with_name("kernel-patches-mainline")
    print("QSPI_SERIES=mainline", file=sys.stderr)
    local_patches = sorted(patch_dir.glob("*.patch"))
    expected_patches = (
        "0001-mainline-enhanced-spi-dma.patch",
        "0002-spi-dw-share-enhanced-dma-engine.patch",
        "0003-spi-dw-rp1-generic-enhanced-dma.patch",
    )
    if tuple(p.name for p in local_patches) != expected_patches:
        raise RuntimeError(f"Unexpected SPI-DW patch series in {patch_dir}")
    for local_patch in local_patches:
        print(f"QSPI_LOCAL_PATCH={local_patch.name} "
              f"SHA256={hashlib.sha256(local_patch.read_bytes()).hexdigest()}",
              file=sys.stderr)
    stage = Path(tempfile.mkdtemp(prefix=".qspi-source-", dir=cache))
    try:
        spi = stage / "drivers/spi"
        spi.mkdir(parents=True)
        for name in FILES:
            (spi / name).write_bytes(read_file(f"drivers/spi/{name}"))
        # An entirely installed series may change earlier patch contexts.
        # Verify it by reversing all patches on a disposable copy only.
        with tempfile.TemporaryDirectory(prefix=".qspi-check-", dir=cache) as check_dir:
            check = Path(check_dir)
            shutil.copytree(spi, check / "drivers/spi")
            installed = True
            for local_patch in reversed(local_patches):
                result = subprocess.run(
                    ["git", "apply", "--no-index", "--whitespace=nowarn", "--reverse"],
                    cwd=check, input=local_patch.read_bytes(),
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                )
                if result.returncode:
                    installed = False
                    break
        for local_patch in local_patches:
            status = "present" if installed else apply_patch(stage, local_patch)
            print(f"SPI_DW_PATCH_STATUS={local_patch.name}:{status}", file=sys.stderr)
        digest = hashlib.sha256()
        for name in FILES:
            digest.update(name.encode())
            digest.update((spi / name).read_bytes())
        final = cache / ("qspi-source-" + digest.hexdigest()[:16])
        if final.exists():
            for name in FILES:
                if (final / "drivers/spi" / name).read_bytes() != (spi / name).read_bytes():
                    raise RuntimeError(f"Existing source cache differs: {final}")
        else:
            stage.rename(final)
        print(final)
    finally:
        if stage.exists():
            shutil.rmtree(stage)


if __name__ == "__main__":
    main()
