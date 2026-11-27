# Third-party components

None of these are stored in this repository. They are fetched at build time
or placed by hand, and keep their own licences. The Commons Clause in
[LICENSE](LICENSE) covers this project's own code only.

| Component | Used by | How it gets here | Licence |
|---|---|---|---|
| [MinHook](https://github.com/TsudaKageyu/minhook) v1.3.3 | `AddrSpaceDiag.asi` (diagnostics only) | CMake `FetchContent` at configure time | BSD 2-Clause |
| [DXVK](https://github.com/doitsujin/dxvk) | the D3D9 implementation behind the proxy, and later in the render host; `tools/test-proxy.ps1` and the replayer use it for testing | not bundled yet: release folders placed by hand (`dxvk-*\`, `build\third_party\`), or the copy FusionFix installs | zlib/libpng |
| Windows SDK headers (`d3d9.h`) | the wrapper generator reads them; the proxy compiles against them | installed with Visual Studio | Microsoft SDK licence |

When a release bundles DXVK, its licence text ships with it.

This project contains no code or binaries from GTA IV, FusionFix or SISCO. It
is tested alongside them, and SISCO's permissions forbid modifying or forking
it.
