# PEM Direct: verify what you run

`ghcr.io/k8sstormcenter/pem-direct` is the PEM on its own. It answers queries itself and needs no Vizier around it; how that endpoint is secured is in [DIRECT_QUERY_SECURITY.md](DIRECT_QUERY_SECURITY.md).

Every release carries three things, all made by [the release workflow](../../../../../.github/workflows/pem_direct_release.yaml) and signed with that workflow's identity through [Sigstore](https://www.sigstore.dev). There is no key to fetch from us and none to lose: the signature says which workflow at which tag made it, and the entry is in Sigstore's public log.

```sh
IMAGE=ghcr.io/k8sstormcenter/pem-direct@sha256:...      # from the release on GitHub
TAG=release/pem-direct/v0.1.0
IDENTITY=https://github.com/k8sstormcenter/pixie/.github/workflows/pem_direct_release.yaml@refs/tags/$TAG
ISSUER=https://token.actions.githubusercontent.com
```

**The signature.** Needs [cosign](https://docs.sigstore.dev/cosign/system_config/installation/) 3.

```sh
cosign verify --certificate-identity "$IDENTITY" --certificate-oidc-issuer "$ISSUER" "$IMAGE"
```

**The SBOM**, CycloneDX 1.6. The same file is attached to the release.

```sh
cosign verify-attestation --type cyclonedx --certificate-identity "$IDENTITY" --certificate-oidc-issuer "$ISSUER" "$IMAGE" |
  jq -r .payload | base64 -d | jq .predicate > pem-direct.cdx.json
```

**The build provenance**: which commit, which workflow, which run.

```sh
gh attestation verify "oci://$IMAGE" --repo k8sstormcenter/pixie \
  --signer-workflow k8sstormcenter/pixie/.github/workflows/pem_direct_release.yaml
```

## What the SBOM is made from

An image scanner finds next to nothing in the PEM, because its libraries are compiled into one binary. The SBOM is therefore written from Bazel's own list of what the image depends on, with the address, version and checksum of each source as Bazel fetched it ([ci/pem_direct_sbom.py](../../../../../ci/pem_direct_sbom.py)).

- Scope `required`: in the image, compiled in or as a file. Scope `excluded`: compilers and build rules, listed because they made the image.
- A source that is changed before it is built names its patches (`pixie:patch`).
- The base is [distroless](https://github.com/GoogleContainerTools/distroless), Debian 13 without OpenSSL and without a shell, with six libraries on top ([container_images.bzl](../../../../../bazel/container_images.bzl)). Its Debian packages are read from the image itself, where any scanner finds them too.
- A source the script cannot describe fails the release, so that a new dependency cannot be missing unnoticed.
- Not covered: what a source has copied into its own tree, such as the third-party folder of a library.
