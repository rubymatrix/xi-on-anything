# Vendored third-party code

## Copied unmodified

With their licences.

| Name | Version | Upstream | Licence | Used for |
|---|---|---|---|---|
| greatest | 1.5.0 | https://github.com/silentbicycle/greatest/archive/refs/tags/v1.5.0.tar.gz (SHA-256 `33e4c93b1b7f631fec173b8675582d1739b1238a5440b7f4ad50582f0cf38c34`) | ISC | test framework (`greatest.h`), tests only |

## Modified

Kept with the code they change, under their own licences. Each modified file says so in its header, with the date
and what changed.

| Name | Version | Upstream | Licence | File | Changed |
|---|---|---|---|---|---|
| libdvm's disc cache (`source/dvm_cache.c`) | v2.1.0 (`3006b93`, the `dvm_cache.o` in libogc 3.1.0's `libfat.a`) | https://github.com/devkitPro/libdvm | ZPL-2.1 ([../wl/platform/wii/LICENSE.libdvm](../wl/platform/wii/LICENSE.libdvm)) | `wl/platform/wii/dvm_cache_wii.c` | 2026-11-22: a call over two pages searches the second again after a miss (libdvm 2.1.0's straddle bug: [../wl/platform/README.md](../wl/platform/README.md), "libdvm's cache"), with a switch; `wl_dvm_cache_wii_is`; the Wii build's settings inline (buffer alignment 32, no debug output, the default aligned-access check and copy); 2026-11-23 (xi, wii/xiwl): `wl_dvm_cache_wii_through`, a transfer straight to or from the disc under the cache that keeps the pages it holds coherent and loads none (the swap file's fixed-size handle) |

The consoles' recompilers are vendored in their own folders, not here: xboxrecomp (MIT) in `xbox/recomp/`
([../xbox/README.md](../xbox/README.md), "Licence and third-party code"), ps2-web-recomp (MIT) in `ps2/recomp/`
([../ps2/README.md](../ps2/README.md) and `ps2/recomp/NOTICE`).
