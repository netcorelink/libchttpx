# Signed APT repository

The release job publishes the amd64 index to the `packages` branch. It signs
`dists/stable/Release` as both `InRelease` and `Release.gpg`. APT verifies
the index and the package checksums through this chain, as described in
[apt-secure](https://manpages.debian.org/bookworm/apt/apt-secure.8.en.html).

The GitHub release includes standalone Linux and macOS downloads. While
`APT_SIGNING_FINGERPRINT` is unset, publication leaves the `packages` branch
and Pages untouched. To enable signed APT updates, configure the secrets
first and set the fingerprint last. A missing key or failed signature check
then stops publication. To add an existing release to APT, run the Release
workflow on `main` with its existing version tag.

| Setting | Type | Value |
| --- | --- | --- |
| `APT_SIGNING_FINGERPRINT` | Variable | Full primary OpenPGP fingerprint in hex without spaces |
| `APT_SIGNING_KEY` | Secret | ASCII-armored private key dedicated to signing the archive |
| `APT_SIGNING_PASSPHRASE` | Secret | Passphrase if the signing key is protected |

Only the signing step needs private material. The Pages job checks the primary
fingerprint, the source template and both signatures before deployment.
It will reject the old unsigned archive until the first signed release.
Publish the fingerprint through a trusted channel. Existing installations must
replace their old source entry using the updated [installation steps](../README.md#installation).
Repeat the key verification and installation when rotating keys.

Run `bash tests/test_apt.sh` on Debian or Ubuntu with `apt-utils`, `dpkg-dev`
and `gnupg` installed. It uses a temporary test key, a local package and isolated
APT state. It does not publish packages or install keys system-wide.
