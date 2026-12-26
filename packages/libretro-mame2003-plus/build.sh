# MAME 2003-Plus, the libretro core mame2003_plus_libretro.so, for one chip (tools/pkg.py:
# libretro-mame2003-plus:rk3326, libretro-mame2003-plus:h700): packages/libretro-mame2003-plus/package.json.
# The helpers (unpack, run, check_flag, put) are packages/libretro/core.sh's.
. /in/packages/libretro/core.sh
unpack mame2003_plus 'mame2003_plus-*.tar.gz'; cd /build/mame2003_plus
run mame2003_plus env CFLAGS="$CPU" LDFLAGS="-Wl,-z,pack-relative-relocs" make -j"$J" platform=unix HIDE= GIT_VERSION=1313f4a
check_flag mame2003_plus; put mame2003_plus_libretro.so mame2003_plus_libretro.so
