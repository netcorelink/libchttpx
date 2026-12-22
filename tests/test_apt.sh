#!/usr/bin/env bash
# Offline integration test. Everything, including the test key and APT state,
# lives in the temporary directory.
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
export GNUPGHOME="$tmp/gnupg"
mkdir -m 700 "$GNUPGHOME"
trap 'gpgconf --kill gpg-agent >/dev/null 2>&1 || true; rm -rf -- "$tmp"' EXIT
gpg --batch --pinentry-mode loopback --passphrase '' --quick-generate-key \
    'libchttpx APT integration test <test@example.invalid>' ed25519 sign 1d
export APT_SIGNING_FINGERPRINT
APT_SIGNING_FINGERPRINT=$(gpg --with-colons --list-secret-keys | awk -F: '$1=="fpr"{print $10; exit}')
repo="$tmp/apt"
mkdir -p "$repo/pool/main/l/libchttpx" "$tmp/pkg/DEBIAN"
cat > "$tmp/pkg/DEBIAN/control" <<'EOF'
Package: libchttpx-dev
Version: 1.0.0
Maintainer: Test <test@example.invalid>
Architecture: amd64
Description: Offline repository test
EOF
dpkg-deb --build --root-owner-group "$tmp/pkg" "$repo/pool/main/l/libchttpx/"
if APT_SIGNING_KEY='' bash packaging/apt-repository.sh sign "$repo" >/dev/null 2>&1; then exit 1; fi
for revision in 1 2; do
    APT_SIGNING_KEY=$(gpg --armor --export-secret-keys "$APT_SIGNING_FINGERPRINT") \
        bash packaging/apt-repository.sh sign "$repo"
    if grep -q ' Release$' "$repo/dists/stable/Release"; then exit 1; fi
done
bash packaging/apt-repository.sh verify "$repo"
mkdir -p "$tmp/lists/partial" "$tmp/cache/archives/partial"
touch "$tmp/status"
sed -e "s|^URIs:.*|URIs: file:$repo|" -e "s|^Signed-By:.*|Signed-By: $repo/libchttpx.gpg|" \
    "$repo/libchttpx.sources" > "$tmp/test.sources"
export APT_CONFIG="$tmp/apt.conf"
mkdir "$tmp/empty"
printf 'Dir::Etc::parts "%s/empty";\nDir::Etc::main "-";\n' "$tmp" > "$APT_CONFIG"
options=(-o "Dir::Etc::sourcelist=$tmp/test.sources" -o Dir::Etc::sourceparts=-
         -o "Dir::State::lists=$tmp/lists" -o "Dir::State::status=$tmp/status"
         -o "Dir::Cache=$tmp/cache" -o APT::Architecture=amd64 -o Acquire::Languages=none)
apt-get "${options[@]}" -o APT::Update::Error-Mode=any update
apt-cache "${options[@]}" show libchttpx-dev | grep -q '^Version: 1.0.0$'
printf '\n' >> "$repo/dists/stable/Release"
if bash packaging/apt-repository.sh verify "$repo" >/dev/null 2>&1; then exit 1; fi
echo 'Signed APT repository tests passed'
