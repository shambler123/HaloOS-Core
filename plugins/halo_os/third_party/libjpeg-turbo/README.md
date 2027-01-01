# libjpeg-turbo 3.0.4 (used by halo_hdmi, "HDMI in")

`halo_hdmi` (plugins/halo_os/halo_hdmi.c) decodes the capture card's MJPEG frames with libjpeg-turbo's TurboJPEG
API (NEON SIMD), linked statically. `build.sh` here fetches the release tarball, checks its SHA-256 and builds
`libturbojpeg.a` with the Android NDK into `.build/` (not in git). `sync_to_apps.sh` calls it.

- Source: https://github.com/libjpeg-turbo/libjpeg-turbo/releases/tag/3.0.4
- Tarball SHA-256: `99130559e7d62e8d695f2c0eaeef912c5828d5b84a0537dcb24c9678c9d5b76b`
- Licences: [LICENSE.md](LICENSE.md) (IJG licence + Modified BSD licence; SIMD code zlib licence) and
  [README.ijg](README.ijg), copied unchanged from the release.

Required notice (IJG licence): **this software is based in part on the work of the Independent JPEG Group.**
