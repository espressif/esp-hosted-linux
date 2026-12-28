# Linux CI images

The `host:linux-*` jobs run in images that hold a compiler and one built x86-64
kernel tree. This folder and `../docker/` hold the recipes for them. The images
are built and pushed by hand; no CI job runs anything from here.

- `kernels.tsv`: kernel versions and the compiler image each one uses
- `publish-linux-images.sh`: builds and pushes the images and writes their
  digests to `../linux-images.yml`
- `../docker/linux-base/`: compiler images
- `../docker/linux-kernel/`: compiler image plus one kernel tree

The ARM images in `../arm-images.yml` are not built from these recipes.

## Prepare a kernel tree

Use an x86-64 Linux machine with Docker and several GB free per kernel. Run this
from the repository root. Build the kernel in the compiler image that
`kernels.tsv` names for it, so that the tree and the CI jobs use the same
compiler.

```bash
VERSION=6.12.105 TOOLCHAIN=gcc13
SDK_ROOT=/srv/esp-hosted-ci/kernel-sdk
ARCHIVE=linux-${VERSION%.0}.tar.xz   # 7.3.0 is released as linux-7.3.tar.xz
URL=https://cdn.kernel.org/pub/linux/kernel/v${VERSION%%.*}.x

curl -fLO "$URL/$ARCHIVE"
curl -fsSL "$URL/sha256sums.asc" | grep " $ARCHIVE\$" | sha256sum -c -
mkdir -p "$SDK_ROOT/$VERSION"
tar -xf "$ARCHIVE" -C "$SDK_ROOT/$VERSION" --strip-components=1

docker build -t "linux-base:$TOOLCHAIN" \
    -f ".gitlab/ci/docker/linux-base/Dockerfile.$TOOLCHAIN" \
    .gitlab/ci/docker/linux-base
docker run --rm -v "$SDK_ROOT/$VERSION:/kernel" -w /kernel \
    "linux-base:$TOOLCHAIN" bash -ec '
    make ARCH=x86 x86_64_defconfig
    scripts/config --enable MODULES --enable MMC --enable SPI --enable USB \
        --module CFG80211 --module BT \
        --disable DEBUG_INFO --disable DEBUG_INFO_BTF --disable WERROR \
        --set-str SYSTEM_TRUSTED_KEYS "" --set-str SYSTEM_REVOCATION_KEYS ""
    make ARCH=x86 olddefconfig
    make ARCH=x86 -j"$(nproc)" vmlinux modules
'
```

Build both `vmlinux` and `modules`: `Module.symvers` needs the symbols of the
kernel and of cfg80211 and Bluetooth.

## Add a kernel version

1. Add the version and its compiler to `kernels.tsv`.
2. Prepare its tree as above.
3. Publish only this version. Pick an `IMAGE_REV` that is not in the registry
   yet; the script does not check this.

   ```bash
   docker login gitlab.espressif.cn:5050
   IMAGE_REV=2 .gitlab/ci/kernel-sdk/publish-linux-images.sh "$VERSION"
   ```

4. Add a `host:linux-*` job to `../linux.yml`, add the version to
   `existing_images` in `../software/coverage-plan.json`, and raise the kernel
   count in `tests/software/test_pipeline_matrix.py`.

The merge request pipeline then builds the driver in all images listed in
`linux-images.yml`.

## Which versions to keep

Keep the long-term kernels that products use, also after kernel.org stops
supporting them. Of the other releases, keep the newest one, and the one before
it while kernel.org still supports it. A new release then replaces the one that
is no longer supported: remove that version in the same places. Leave its image
in the registry, because pipelines of older commits still use it.
