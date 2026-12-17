# Third-party code

Copied unchanged from the official repositories. Not formatted by our
clang-format (see `.clang-format` here) and built with warnings turned off
for these files only (see `CMakeLists.txt`). Used by the phone page
(`src/phone/`).

| Library | Version | Files | License |
|---|---|---|---|
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) | v0.70.0 | `cpp-httplib/httplib.h` | MIT (`cpp-httplib/LICENSE`) |
| [QR Code generator (C++)](https://github.com/nayuki/QR-Code-generator) | v1.8.0 | `qrcodegen/qrcodegen.hpp`, `qrcodegen/qrcodegen.cpp` | MIT (`qrcodegen/LICENSE`, the License section of the project's Readme) |

Sources:

- https://raw.githubusercontent.com/yhirose/cpp-httplib/v0.70.0/httplib.h
- https://raw.githubusercontent.com/yhirose/cpp-httplib/v0.70.0/LICENSE
- https://raw.githubusercontent.com/nayuki/QR-Code-generator/v1.8.0/cpp/qrcodegen.hpp
- https://raw.githubusercontent.com/nayuki/QR-Code-generator/v1.8.0/cpp/qrcodegen.cpp
- https://raw.githubusercontent.com/nayuki/QR-Code-generator/v1.8.0/Readme.markdown (License section)

SHA-256:

```
afeedaf2711c84793bfd09c9a20abf1b67747163f9b0be72f860e93de8ddba55  cpp-httplib/httplib.h
4b45cbe16d7b71b89ae6127e26e0d90a029198ca5e958ad8e3d0b8bbed364d8b  cpp-httplib/LICENSE
b779c3b156cf7a57ce789d6fee4fc991ccc2913774d26c909d22bb8f26b2a793  qrcodegen/qrcodegen.hpp
1f3b3fcdac6954c32cf583ccd02ec9b5901f756a38c461acedc70be4a77d3757  qrcodegen/qrcodegen.cpp
```

cpp-httplib is used without TLS, compression or any other option (plain
HTTP on the local network only). To update: download the files of a new
release tag, update the table and the hashes, rebuild.

Packaging: copies of both licences are shipped with the plugin in
`data/licenses/` (`LICENSE-cpp-httplib.txt`, `LICENSE-qrcodegen.txt`), as
`data/` is installed on every platform. Keep them in step when updating.
