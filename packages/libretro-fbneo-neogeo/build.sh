# FinalBurn Neo (Neo Geo subset), the libretro core fbneo_neogeo_libretro.so, for one chip (tools/pkg.py:
# libretro-fbneo-neogeo:rk3326, libretro-fbneo-neogeo:h700): packages/libretro-fbneo-neogeo/package.json.
# The helpers (unpack, run, check_flag, put) are packages/libretro/core.sh's.
. /in/packages/libretro/core.sh
unpack fbneo 'fbneo-*.tar.gz'; cd /build/fbneo/src/burner/libretro
run fbneo env CFLAGS="$CPU" CXXFLAGS="$CPU" LDFLAGS="-Wl,-z,pack-relative-relocs" make -j"$J" platform=unix SUBSET=neogeo REGEN_HEADERS=1 GIT_VERSION=a559778
check_flag fbneo; put fbneo_neogeo_libretro.so fbneo_neogeo_libretro.so
