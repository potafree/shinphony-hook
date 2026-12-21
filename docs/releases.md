# How a Hook release is made

This note describes the path from a commit in this repository to the binaries
Hook installs and updates to, and what each step lets you check yourself. For
the trust chain and the rebuild procedure, see [verify.md](verify.md).

## Sequence numbers and tags

Every release has a sequence `YYYYMMDDNN` (date plus a two-digit counter), which
is also its tag, `hook-vYYYYMMDDNN`. The sequence is compiled into the binary
(`-X main.releaseSequence=…`) and is the TUF metadata version, so a newer
release always has a larger number and a rollback is refused.

## From a tag to a published release

1. **A green commit on `main`.** Every commit on `main` gets a complete CI run
   (`.github/workflows/ci.yml`): the scrub gate, `go vet`, the short test suite
   with the race detector, the generated scenario corpora, the six release
   builds and the Hook App checks. A release is cut only from a commit whose run
   passed.
2. **An annotated tag in this repository.** The tag message is the release note
   shown on <https://shinphony.app/hook> and in the update.
3. **Build without secrets.** The maintainers' release pipeline checks out the
   tag and, in a job that holds no keys, runs the tests again and builds the six
   targets with `tool/bundle.sh`. It also checks that `deploy/root.json` and
   `deploy/bootstrap-public-key.txt` in the tag are the trust root the pipeline
   signs with.
4. **Sign in a separate job.** Only the binaries, `install.sh` and the release
   notes are handed over, as files. The job that holds the targets, snapshot,
   timestamp and bootstrap keys signs them with `cmd/release` and checks the
   result with `cmd/verifyrelease`; it executes nothing from the build. The
   root key is offline and never used by the pipeline.
5. **Publish.** Content-addressed files go up first
   (`https://downloads.potafree.net/agent/targets/agent/<sha256>.<platform>`),
   then the versioned metadata, and the stable manifest last, so a client
   never sees metadata that points at a missing file. The three most recent
   releases stay available.

### Signature refresh

Signed metadata is valid for 30 days. When the live release is within ten days
of expiry and nothing newer was tagged, the pipeline rebuilds the newest
released tag under the next free sequence and signs it again. The code is the
same; only the sequence compiled into the binary differs, so the hashes change
and Hooks update once. Such a release can be rebuilt and compared like any
other, with its own sequence.

## What updates on your machine

The Hook checks for updates once a day at a fixed minute between 03:00 and
05:00 local time (and when its service starts if the last check is older than
a day). It verifies the TUF metadata against the root it already trusts,
downloads only `agent/<os>-<arch>`, checks the signed SHA-256 and length, and
installs it as `~/.shinphony-agent/shinphony-hook-<sha256>`. The state of the
last check is in `~/.shinphony-agent/updates/state.json`.

## The Hook App target

Releases can also carry the Hook App (the optional desktop app that manages
pairing and hosts the remote screen) as an additional TUF target of the same
sequence:

| Target | File |
| --- | --- |
| `app/darwin-universal` | a zip of the signed, notarized and stapled macOS app (x86_64 and arm64) |
| `app/windows-amd64`, `app/windows-arm64` | later |
| `app/linux-amd64` | a zip of the Flutter Linux release bundle (`app/tool/package_linux.sh`), unsigned, pinned by hash; see `docs/screen-host.md` |

The target's `custom` field (contract `apiVersion: 1`) carries `kind: "app"`,
the platform, the app version (`CFBundleShortVersionString+CFBundleVersion` on
macOS; the build number is the app's own, unrelated to the Hook sequence), the
release `sequence`, the expected `bundleId` and Apple `teamId`, and `minHook`,
the first Hook sequence that can install it (0 for any). The download is
`https://downloads.potafree.net/agent/targets/app/<sha256>.<platform>`.

How it gets there:

- The macOS app is built from `app/`, signed with a Developer ID certificate
  with the hardened runtime, notarized by Apple and stapled on a maintainer's
  Mac. No Apple signing credential is stored in CI.
- The zip is pinned by its SHA-256 in the release pipeline's configuration,
  through a reviewed change.
- Before signing, the pipeline downloads the zip, checks the pinned hash and,
  on a macOS machine without any secret, checks again: `codesign --verify
  --deep --strict`, a Developer ID Application certificate of the expected
  team, the hardened runtime, the bundle id `net.potafree.shinphony.hook`, the
  pinned version, `spctl` reporting a notarized Developer ID app, `xcrun
  stapler validate`, and both architectures in the executable.
- The signing job checks the hash once more and signs it into `targets.json`
  next to the six Hook binaries.

The manifest the phone app and `install.sh` read lists only the Hook binaries,
and Hooks that do not know about the app only ever request their own
`agent/<os>-<arch>` target, so an app target changes nothing for them.

## What you can verify

- **Hashes and signatures:** <https://shinphony.app/hook>, or
  `go run ./cmd/verifyrelease --metadata-url https://downloads.potafree.net/agent/stable/metadata --pinned-root-file deploy/root.json`.
- **The Hook binaries are this source:** from a checkout of the release tag,
  `tool/verify_reproducible.sh <sequence>` verifies the live metadata and
  rebuilds all six targets in a clean module and build cache; every target
  must print `MATCH` ([verify.md](verify.md)). The release must be the current
  one, since the script checks the live metadata.
- **An installed binary:** its file name is its SHA-256; `shasum -a 256` must
  give the same value, and it must be the signed hash for your platform.
- **The Hook App:** it is not rebuilt bit for bit (signing and notarization
  happen after the build), so check what Apple and the signature say about the
  installed copy:

  ```sh
  app="$HOME/Applications/Shinphony Hook.app"   # or wherever it is installed
  codesign --verify --deep --strict --verbose=2 "$app"
  spctl --assess --type execute -vv "$app"   # source=Notarized Developer ID
  xcrun stapler validate "$app"
  ```

  The zip's signed SHA-256 is the `app/darwin-universal` entry of the
  verified `targets.json`. `cmd/verifyrelease` in this repository does not
  report app targets yet.
