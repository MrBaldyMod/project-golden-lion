# Local changes to the SDK

This `sdk/` is XboxXBE-Recomp v0.1.0 (`SDK_VERSION`). Every change made here is listed below: what, why, and
where it came from, so it can be sent upstream or reapplied after an SDK update.

| Change | Files | Why | Source |
|---|---|---|---|
| `xbe_symbols --candidates <file>`: for each name left at 0, lists byte matches with callees ignored and the starts with the most constants in common | `tools/symbols/main.cpp` | finding XDK functions for a build the SDK has no signatures for (4928) | ported from a sibling XboxXBE-Recomp project's local SDK changes (generic tooling only) |
| `xbe_symbols --check <config.toml> <sdk>/xdk`: checks hand-filled addresses against the build's signatures (same bytes, or same calling convention) | `tools/symbols/main.cpp` | verifying hand-found 4928 addresses before `--sign` | same |
| `xbe_symbols` keeps a relative XBE path as given in the written config (`[xbe] path`) instead of always `assets/<file name>` | `tools/symbols/main.cpp` | XBEs kept in a subfolder of `assets/` | same |
| `D3DDevice_CreateVertexShader` writes the program's instruction count at record `+8`, where the library's own `D3DDevice_GetVertexShaderSize` reads it (`[handle + 7]`) | `runtime/xdk/d3d8.cpp` | the record was all zeros, so a title sizing its shaders that way (to lay them out in program memory) got 0 and loaded them over each other | written for this project, see `docs/xdk4928.md` (Runtime review) |
| XDK 4928 support: `xdk/4928/signatures.toml` (signed from verified addresses), `xdk/4928/layout.toml` (41 keys, each proven) | `xdk/4928/` | Medal of Honor: Frontline links XDK 4928 | written for this project, see `docs/xdk4928.md` |
| DXT textures whose level 0 is not whole 4x4 blocks (2x2, 1x1, 8x2...) are decoded to BGRA8 on the CPU at their own size (`TextureFormat`, `DecodeLevel`), instead of being uploaded padded to 4x4 | `runtime/gpu/texture.{h,cpp}`, `runtime/gpu/{d3d11,d3d12,vulkan,texturedumper}.cpp` | padded, [0, 1] texture coordinates sampled the block's unused texels too: Frontline's 2x2 DXT1 full-screen black covered only the top-left quarter and faded out over the rest (grey gradient behind the D-Day intro poem) | written for this project |
