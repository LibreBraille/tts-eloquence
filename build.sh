#!/bin/sh
# Build the Eloquence (ReLoq-C) provider for Bread OS readers.
#
#   sh build.sh RELOQ_SRC [OUT]
#
# RELOQ_SRC is a tree of hozosch/Reloq-C (the recipe pins the commit by hash).
# It is never modified: each architecture builds in its own copy under OUT,
# with the patches in patches/ applied.
# OUT defaults to ./dist and receives:
#   provider          static Cortex-A5 hard-float ARM executable, stripped
#   provider.unstripped
#   provider-host     the same program for this machine, used by the tests
#   dictionaries/     the community .dic files from the engine tree
#   build-host/       patched host source tree and build, used by test_ini_cache.py
#   build-arm/        patched ARM source tree and build
#
# Needs Debian gcc, arm-linux-gnueabihf-gcc 14, make, patch and python3.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
source=$(cd "${1:?usage: sh build.sh RELOQ_SRC [OUT]}" && pwd)
mkdir -p "${2:-$here/dist}"
out=$(cd "${2:-$here/dist}" && pwd)
jobs=${JOBS:-4}
cd "$here"

# Apply only exact-context patches: no fuzz, no offsets that fail the dry run.
# Any other difference means the tree is not the one the patches were made for.
apply_patches() {
    tree=$1
    for patch_file in "$here"/patches/*.patch; do
        test -f "$patch_file" || continue
        if ! patch -d "$tree" -p1 --batch --fuzz=0 --forward --dry-run < "$patch_file" >/dev/null 2>&1; then
            echo "Patch does not match the engine source: $patch_file" >&2
            exit 1
        fi
        patch -d "$tree" -p1 --batch --fuzz=0 --forward < "$patch_file"
    done
}

# The warm-session helper compares this identity to detect a replaced package.
build_id=$(python3 - <<'PY'
import hashlib
from pathlib import Path
digest=hashlib.sha256()
for path in sorted([Path(name) for name in ("provider.c","session.c","session.h","session-engine.inc","session-runtime.inc","build.sh")] + list(Path("patches").glob("*.patch"))):
    digest.update(str(path).encode("utf-8")+b"\0"+path.read_bytes())
print(digest.hexdigest())
PY
)

# Independent source trees prevent host/target objects sharing upstream's fixed paths.
for arch in host arm; do
    tree="$out/build-$arch"
    rm -rf "$tree"
    mkdir -p "$tree"
    (cd "$source" && tar -cf - .) | tar -x -C "$tree"
    apply_patches "$tree"
    case "$arch" in
        host) cc=gcc; ar=gcc-ar; cpu=''; libc_flags=''; output=provider-host ;;
        arm) cc=arm-linux-gnueabihf-gcc; ar=arm-linux-gnueabihf-gcc-ar
             cpu='-mcpu=cortex-a5 -mthumb -mfpu=vfpv3-d16 -mfloat-abi=hard'; output=provider
             # Static ARM links with long interworking veneers can lose the
             # Thumb bit in IFUNC resolver relocations. Select the ordinary
             # VFPv3/ARMv7 implementations directly; no runtime CPU dispatch
             # is needed for this fixed Cortex-A5 target.
             libc_flags='-Wl,-u,__memcpy_vfp,--defsym,memcpy=__memcpy_vfp,-u,__memchr_noneon,--defsym,memchr=__memchr_noneon' ;;
    esac
    make -C "$tree/eci" -j"$jobs" CC="$cc" AR="$ar" \
        CFLAGS="-O2 -std=c11 -Wall -Wextra -pedantic -fsigned-char $cpu" \
        PROVIDER_OPT="-O2 -fsigned-char $cpu" PROVIDER_LTO= libreloq_eci.so
    "$cc" -O2 -std=c11 -Wall -Wextra -Wno-misleading-indentation -fsigned-char $cpu \
        -static -fno-strict-aliasing -ffp-contract=off -I"$tree/include" "-DELOQ_BUILD_ID=\"$build_id\"" provider.c session.c \
        "$tree"/eci/build/posix/*.o "$tree/vendor/openevv61/build/release/libreloq61.a" \
        -pthread -Wl,--gc-sections,--no-undefined $libc_flags -lm -o "$out/$output"
done
cp "$out/provider" "$out/provider.unstripped"
arm-linux-gnueabihf-strip --strip-unneeded "$out/provider"

rm -rf "$out/dictionaries"
mkdir -p "$out/dictionaries"
for file in "$source"/data/community/*.dic; do
    test ! -f "$file" || cp "$file" "$out/dictionaries/"
done
