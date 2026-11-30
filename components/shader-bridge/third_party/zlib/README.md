# zlib 1.3.2 (vendored, unmodified)

Upstream: https://zlib.net — zlib 1.3.2 (ChangeLog in this directory is the
upstream one, so the version is auditable without leaving the tree).

The exact subset needed for the shader working set: `inflate` (raw deflate, for
the shader records, and zlib-wrapped, for `XBCH`), and `deflate` + `compress`
only so the gate can build its own archive fixtures instead of committing one.

Files are byte-identical to upstream. Do not edit them; a fix belongs upstream.
Only `components/shader-bridge/src/shader_library.cpp` and the test fixtures use
this code — the bridge DLL itself does not link it.

License: zlib (see `LICENSE`), compatible with this project's GPL-3.0-only.
