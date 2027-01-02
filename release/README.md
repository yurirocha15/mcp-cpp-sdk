# Release tooling

The Python modules that build, sign and check the SDK's release archives and
packages. The release workflows in `.github/workflows` run them; building or
using the SDK does not need them.

## Changing the tooling

Run the tests. They need the GitHub CLI 2.96.0 or newer installed, but use no
network and no credentials:

```sh
python3 -m unittest discover -s test/release -p 'test_*.py' -v
```

`python3 -m release.cli` runs the offline steps by hand:

```sh
python3 -m release.cli validate-version "$(cat VERSION)" --stable-only
python3 -m release.cli source-archives \
  --root . \
  --inventory release/source-archive-inventory.txt \
  --version "$(cat VERSION)" \
  --source-date-epoch 1700000000 \
  --output-dir dist
python3 -m release.cli checksums --output dist/SHA256SUMS dist/*
```

The workflows start the other modules through `scripts/run_release_tool.py`,
which runs Python isolated and accepts only the modules it lists.

## Changing a Conan dependency

`windows/conan.lock` is shared by the Windows build and by both Conan package
checks, so it must resolve the repository `conanfile.py` and the ConanCenter
recipe in `packaging/conan-center/all/` with the Windows and Linux profiles,
static and shared. After changing a dependency, extend it with the Conan version
of `windows/conan-requirements.txt`, keeping the other recipe revisions:

```sh
conan lock create . --lockfile=release/windows/conan.lock \
  --lockfile-partial --lockfile-clean --lockfile-out=release/windows/conan.lock \
  -pr:h release/windows/conan-msvc-release.profile \
  -pr:b release/windows/conan-msvc-release.profile
```

Then repeat `conan lock create` with `--lockfile-partial` (without
`--lockfile-clean`) for a rendered copy of the ConanCenter recipe
(`--version <version>`) under both profiles and both values of
`-o '&:shared=True|False'`, and confirm each combination with
`conan graph info` and the final lock.
