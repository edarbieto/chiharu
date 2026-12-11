#!/bin/sh
# Fetches the prebuilt Switch dependencies the core is tested with (curl with
# WebSocket, simdutf, ffmpeg with nvtegra, ...) from chiaki-ng/native-deps
# into deps/nx. devkitPro's own switch-curl is too old for the core.
set -eu

RELEASE=nx-deps-281126
SHA256=20efb5167e769202724beddc87902c53812c93b2d00e32ef85d7ec5e73bab259
URL="https://github.com/chiaki-ng/native-deps/releases/download/${RELEASE}/build.tar.gz"

root=$(cd "$(dirname "$0")/.." && pwd)
dest="${root}/deps/nx"

if [ "$(cat "${dest}/RELEASE" 2>/dev/null)" = "${RELEASE}" ]; then
    echo "deps/nx is already ${RELEASE}"
    exit 0
fi

tmp=$(mktemp -d)
trap 'rm -rf "${tmp}"' EXIT

echo "Downloading ${RELEASE}"
curl -fsSL -o "${tmp}/build.tar.gz" "${URL}"
echo "${SHA256}  ${tmp}/build.tar.gz" | sha256sum -c --quiet -

rm -rf "${dest}"
mkdir -p "${dest}"
tar -xzf "${tmp}/build.tar.gz" -C "${dest}"
(cd "${dest}" && sha256sum -c --quiet SHA256SUMS)

# The .pc files carry the build machine's paths (prefix, libdir, flags);
# point them all here.
for pc in "${dest}"/*/lib/pkgconfig/*.pc; do
    lib=$(basename "$(dirname "$(dirname "$(dirname "${pc}")")")")
    sed -i -e "s|^prefix=.*|prefix=${dest}/${lib}|" \
        -e "s|/[^ =]*/pool/|${dest}/|g" "${pc}"
done

echo "${RELEASE}" > "${dest}/RELEASE"
echo "deps/nx ready (${RELEASE})"
