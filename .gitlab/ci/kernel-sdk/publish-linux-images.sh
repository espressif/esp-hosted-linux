#!/usr/bin/env bash
set -euo pipefail

# Build and push the Linux CI images from prepared kernel trees, then write
# their digests to .gitlab/ci/linux-images.yml. Run it by hand on an x86-64
# Linux machine; no CI job uses it. README.md explains how to prepare a tree.
#
# Usage:
#   docker login gitlab.espressif.cn:5050
#   IMAGE_REV=<unused tag suffix> publish-linux-images.sh [kernel-version ...]
#
# Without arguments, every kernel in kernels.tsv is published. With arguments,
# only those kernels are, and the other digests stay as they are.
#
# Optional:
#   SDK_ROOT=/srv/esp-hosted-ci/kernel-sdk
#   REGISTRY_IMAGE=gitlab.espressif.cn:5050/wireless/esp-hosted-linux

die() { echo "ERROR: $*" >&2; exit 1; }

# CI pins digests. Pushing to a used tag would leave the old image untagged,
# and a registry cleanup could then delete an image that CI still needs.
: "${IMAGE_REV:?set IMAGE_REV to a tag suffix that is not in the registry yet}"

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)"
SDK_ROOT="${SDK_ROOT:-/srv/esp-hosted-ci/kernel-sdk}"
REGISTRY_IMAGE="${REGISTRY_IMAGE:-gitlab.espressif.cn:5050/wireless/esp-hosted-linux}"
TABLE="${ROOT}/.gitlab/ci/kernel-sdk/kernels.tsv"
BASE_DOCKER_DIR="${ROOT}/.gitlab/ci/docker/linux-base"
KERNEL_DOCKERFILE="${ROOT}/.gitlab/ci/docker/linux-kernel/Dockerfile"
OUTPUT="${ROOT}/.gitlab/ci/linux-images.yml"

# The CI runners are x86-64, whatever machine builds the images.
export DOCKER_DEFAULT_PLATFORM=linux/amd64

# 6.12.105 -> LINUX_IMAGE_6_12
var_name() {
    local major minor
    IFS=. read -r major minor _ <<< "$1"
    echo "LINUX_IMAGE_${major}_${minor}"
}

versions=()
toolchains=()
while read -r version toolchain; do
    [[ -z "${version}" || "${version}" == \#* ]] && continue
    versions+=("${version}")
    toolchains+=("${toolchain}")
done < "${TABLE}"

for requested in "$@"; do
    [[ " ${versions[*]} " == *" ${requested} "* ]] ||
        die "${requested} is not in ${TABLE}"
done

is_selected() {
    local version="$1"
    shift
    [[ $# -eq 0 || " $* " == *" ${version} "* ]]
}

check_sdk() {
    local version="$1" sdk="${SDK_ROOT}/$1" file sym actual rc=0
    for file in Makefile .config Module.symvers; do
        [[ -s "${sdk}/${file}" ]] ||
            { echo "MISSING: ${sdk}/${file}" >&2; return 1; }
    done
    actual="$(make -s -C "${sdk}" kernelversion)"
    [[ "${actual}" == "${version}" ]] ||
        { echo "WRONG VERSION: ${sdk} reports ${actual}" >&2; rc=1; }
    # Same list as in .gitlab/ci/scripts/linux-build.sh.
    for sym in CFG80211 BT MMC SPI USB; do
        grep -Eq "^CONFIG_${sym}=(y|m)$" "${sdk}/.config" ||
            { echo "MISSING: CONFIG_${sym} in ${sdk}/.config" >&2; rc=1; }
    done
    return "${rc}"
}

# Check everything before building or pushing anything.
refs=()
needed_toolchains=" "
failed=0
for i in "${!versions[@]}"; do
    version="${versions[i]}"
    toolchain="${toolchains[i]}"
    refs[i]=""
    if is_selected "${version}" "$@"; then
        [[ -f "${BASE_DOCKER_DIR}/Dockerfile.${toolchain}" ]] ||
            { echo "UNKNOWN TOOLCHAIN: ${toolchain} (${version})" >&2; failed=1; }
        check_sdk "${version}" || failed=1
        [[ "${needed_toolchains}" == *" ${toolchain} "* ]] ||
            needed_toolchains+="${toolchain} "
    else
        var="$(var_name "${version}")"
        refs[i]="$(sed -n "s/^  ${var}: \"\(.*\)\"$/\1/p" "${OUTPUT}")"
        [[ -n "${refs[i]}" ]] ||
            { echo "NO DIGEST: ${var} in ${OUTPUT}; publish ${version} too" >&2; failed=1; }
    fi
done
(( failed == 0 )) || die "nothing was built or published"

for toolchain in ${needed_toolchains}; do
    image="${REGISTRY_IMAGE}/ci/linux-base:${toolchain}-${IMAGE_REV}"
    echo "=== Building ${image} ==="
    docker build \
        --pull \
        -f "${BASE_DOCKER_DIR}/Dockerfile.${toolchain}" \
        -t "${image}" \
        "${BASE_DOCKER_DIR}"
    docker push "${image}"
done

tmp="$(mktemp -d)"
trap 'rm -rf "${tmp}"' EXIT

for i in "${!versions[@]}"; do
    [[ -z "${refs[i]}" ]] || continue
    version="${versions[i]}"
    toolchain="${toolchains[i]}"
    image="${REGISTRY_IMAGE}/ci/linux-kernel:${version}-${toolchain}-${IMAGE_REV}"

    echo "=== Building ${image} ==="
    mkdir "${tmp}/sdk"
    rsync -a "${SDK_ROOT}/${version}/" "${tmp}/sdk/"
    docker build \
        --build-arg "BASE_IMAGE=${REGISTRY_IMAGE}/ci/linux-base:${toolchain}-${IMAGE_REV}" \
        --build-arg "KERNEL_VERSION=${version}" \
        -f "${KERNEL_DOCKERFILE}" \
        -t "${image}" \
        "${tmp}"
    # A built kernel tree takes several GB, so keep one copy at a time.
    rm -rf "${tmp}/sdk"

    echo "=== Checking ${image} ==="
    docker run --rm -e "GCC_MAJOR=${toolchain#gcc}" "${image}" bash -ec '
        test -s "$KERNEL/.config"
        test -s "$KERNEL/Module.symvers"
        echo "kernel=$(make -s -C "$KERNEL" kernelversion)"
        gcc --version | head -1
        test "$(gcc -dumpversion | cut -d. -f1)" = "$GCC_MAJOR"
    '

    docker push "${image}"
    # An image can carry digests of several registries. Take the one just pushed.
    digests="$(docker inspect --format '{{range .RepoDigests}}{{println .}}{{end}}' "${image}")"
    refs[i]="$(grep -m1 -F "${REGISTRY_IMAGE}/ci/linux-kernel@sha256:" <<< "${digests}")" ||
        die "no pushed digest for ${image}"
done

{
    echo "# Generated by .gitlab/ci/kernel-sdk/publish-linux-images.sh"
    echo "# Do not hand-edit image digests."
    echo "variables:"
    for i in "${!versions[@]}"; do
        echo "  $(var_name "${versions[i]}"): \"${refs[i]}\""
    done
} > "${OUTPUT}"

echo "=== Wrote ${OUTPUT} ==="
cat "${OUTPUT}"
