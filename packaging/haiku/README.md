# Packaging on Haiku x86_64

Configure with `cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release`.
Run `cmake --build build-release --target hpkg -j$(nproc)` to stage the
app and documentation under `build-release/hpkg-stage/` and create an
installable local package in `build-release/`. Inspect it with `package list`.
The normal build does not install anything. To stage without packaging, use
`cmake --install build-release --prefix /absolute/staging/path` after building.

Runtime requires Haiku, SQLite, libcurl, libcrypto 3, bash, diff, find, grep.
Git is optional. The compiler, CMake, headers, resource tools and JSON headers
are build dependencies only; see the project README.

For HaikuPorts, verify the tag URL in `haicode.recipe.in` and supply the exact
downloaded release archive to CMake as
`-DHAICODE_SOURCE_ARCHIVE=/absolute/path/to/v1.0.0.tar.gz`. The generated
recipe in the build directory uses the CMake version and that archive's SHA-256.
Validate with HaikuPorter before publication. A local package build does not
verify the remote tag or replace a clean-system installation and first launch.
