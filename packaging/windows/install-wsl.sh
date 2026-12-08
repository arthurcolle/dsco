#!/usr/bin/env bash
# Install the published Linux runtime into the selected WSL user's home.
set -euo pipefail
release=${1:-latest}
if [[ $release == latest ]]; then
    route=releases/latest/download
elif [[ $release =~ ^v[0-9]+\.[0-9]+\.[0-9]+([.-][a-zA-Z0-9.-]+)?$ ]]; then
    route=releases/download/$release
else
    echo "Expected latest or a release tag such as v1.1.0." >&2
    exit 2
fi

# shellcheck disable=SC1091
source /etc/os-release
if [[ $ID != ubuntu || $VERSION_ID != 24.04 ]]; then
    echo "The packaged runtime expects Ubuntu 24.04. Select the Ubuntu-24.04 WSL distribution." >&2
    exit 1
fi
case $(uname -m) in
    x86_64) arch=x64 ;;
    aarch64) arch=arm64 ;;
    *) echo "Unsupported WSL CPU: $(uname -m)" >&2; exit 1 ;;
esac

asset=dsco-linux-$arch.tar.gz
url=https://github.com/arthurcolle/dsco/$route/$asset
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT
cd "$stage"

packages=(ca-certificates curl libcurl4t64 libsqlite3-0 zlib1g libreadline8t64
          libhiredis1.1.0 libsodium23 libmbedtls14t64 libuv1t64)
missing=()
for package in "${packages[@]}"; do
    if [[ $(dpkg-query -W -f='${db:Status-Status}' "$package" 2>/dev/null) != installed ]]; then
        missing+=("$package")
    fi
done
if (( ${#missing[@]} )); then
    elevate=()
    if (( EUID != 0 )); then elevate=(sudo); fi
    "${elevate[@]}" apt-get update
    "${elevate[@]}" apt-get install -y --no-install-recommends "${missing[@]}"
fi
fetch=(curl --fail --silent --show-error --location --proto '=https' --proto-redir '=https' --retry 2)
if ! "${fetch[@]}" "$url.sha256" -o checksum; then
    echo "Cannot retrieve the checksum for $asset ($release). Check release availability and your network." >&2
    exit 1
fi
read -r digest filename < checksum
if [[ ! $digest =~ ^[[:xdigit:]]{64}$ || ${filename##*/} != "$asset" ]]; then
    echo "Invalid release checksum for $asset." >&2
    exit 1
fi
"${fetch[@]}" "$url" -o "$asset"
if ! printf '%s  %s\n' "$digest" "$asset" | sha256sum --check --status; then
    echo "Checksum mismatch for $asset. The installed DSCO was preserved." >&2
    exit 1
fi
# Extract only the executable, into a file we own.
tar -xOzf "$asset" dsco > runtime
bindir=$HOME/.local/bin
mkdir -p "$bindir"
candidate=$(mktemp "$bindir/.dsco-install.XXXXXXXX")
trap 'rm -rf -- "$stage"; rm -f -- "$candidate"' EXIT
install -m 755 runtime "$candidate"
"$candidate" --version
mv -fT -- "$candidate" "$bindir/dsco"
