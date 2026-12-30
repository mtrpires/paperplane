# pp-portcursor: ports-only DRM cursor gate (LD_PRELOAD, glibc shared library).
set -eu
: "${CPU:?}"
cp /in/packages/pp-portcursor/pp_portcursor.c /tmp/pp_portcursor.c
cd /tmp
gcc -std=gnu11 -O2 $CPU -mno-outline-atomics -fPIC -shared \
  -Wall -Wextra -Werror \
  -Wl,--as-needed -Wl,--build-id=none -s \
  -o /out/libpp-portcursor.so pp_portcursor.c -ldl -lpthread
ls -lh /out/libpp-portcursor.so
