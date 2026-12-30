# ppmdns: PaperJetOS static aarch64 musl mDNS responder for paperjet.local.
set -eu
cp /in/packages/ppmdns/ppmdns.c /tmp/ppmdns.c
cd /tmp
gcc -std=gnu11 -Os -mcpu=cortex-a35 -Wall -Wextra -Werror -static -no-pie -fno-pie \
  -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,--build-id=none -s \
  -o /out/ppmdns ppmdns.c
apk info -v 2>/dev/null | grep -E "^(gcc|musl|musl-dev|binutils)-[0-9]" | sort >/out/toolchain.txt
gcc --version | head -1 >>/out/toolchain.txt
