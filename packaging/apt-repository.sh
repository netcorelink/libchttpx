#!/usr/bin/env bash
# Build and verify signed Debian archive metadata in the packages checkout.
set -euo pipefail
mode=${1:?expected sign or verify}
root=$(realpath "${2:?expected apt directory}")
dist="$root/dists/stable"
here=$(cd "$(dirname "$0")" && pwd)
fingerprint=${APT_SIGNING_FINGERPRINT:?set the pinned primary key fingerprint}
fingerprint=${fingerprint^^}
[[ $fingerprint =~ ^[0-9A-F]{40}$ || $fingerprint =~ ^[0-9A-F]{64}$ ]] || exit 1
export GNUPGHOME
GNUPGHOME=$(mktemp -d)
trap 'gpgconf --kill gpg-agent >/dev/null 2>&1 || true; rm -rf -- "$GNUPGHOME"' EXIT

if [[ $mode == sign ]]; then
    : "${APT_SIGNING_KEY:?set the ASCII-armored private release key}"
    printf '%s\n' "$APT_SIGNING_KEY" | gpg --batch --quiet --import
    unset APT_SIGNING_KEY
    gpg --batch --list-secret-keys "$fingerprint" >/dev/null

    mkdir -p "$dist/main/binary-amd64"
    cd "$root"
    dpkg-scanpackages --arch amd64 pool /dev/null > "$dist/main/binary-amd64/Packages"
    test -s "$dist/main/binary-amd64/Packages"
    gzip -9nc "$dist/main/binary-amd64/Packages" > "$dist/main/binary-amd64/Packages.gz"
    # Generate the index without including metadata from the previous release.
    rm -f -- "$dist/Release" "$dist/InRelease" "$dist/Release.gpg"
    apt-ftparchive \
        -o APT::FTPArchive::Release::Origin=netcorelink \
        -o APT::FTPArchive::Release::Label=libchttpx \
        -o APT::FTPArchive::Release::Suite=stable \
        -o APT::FTPArchive::Release::Codename=stable \
        -o APT::FTPArchive::Release::Architectures=amd64 \
        -o APT::FTPArchive::Release::Components=main \
        -o APT::FTPArchive::Release::Description="libchttpx APT repository" \
        release "$dist" > "$GNUPGHOME/Release"
    cp "$GNUPGHOME/Release" "$dist/Release"
    sign_release() {
        printf '%s\n' "${APT_SIGNING_PASSPHRASE:-}" |
            gpg --batch --yes --pinentry-mode loopback --passphrase-fd 0 --local-user "$fingerprint" \
                --digest-algo SHA256 "$@" "$dist/Release"
    }
    sign_release --output "$dist/InRelease" --clearsign
    sign_release --output "$dist/Release.gpg" --armor --detach-sign
    unset APT_SIGNING_PASSPHRASE
    gpg --batch --export-options export-minimal --export "$fingerprint" > "$root/libchttpx.gpg"
    cp "$here/libchttpx.sources" "$root/libchttpx.sources"
elif [[ $mode != verify ]]; then
    exit 2
fi

# Pages independently checks the exact source policy, key identity and both signatures.
cmp "$here/libchttpx.sources" "$root/libchttpx.sources"
primary=$(gpg --batch --with-colons --show-keys "$root/libchttpx.gpg" |
    awk -F: '$1=="pub"{key=1} key && $1=="fpr"{print $10; key=0}')
[[ $primary == "$fingerprint" ]]
gpgv --keyring "$root/libchttpx.gpg" "$dist/Release.gpg" "$dist/Release"
gpgv --keyring "$root/libchttpx.gpg" --output - "$dist/InRelease" | cmp - "$dist/Release"
