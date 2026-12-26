# Khronos Vulkan-Tools (vulkaninfo + vkcube with VK_KHR_display) for RK3326.
set -eu
: "${CPU:?}"
J=${JOBS:-$(nproc)}
for t in /deps/glvnd /deps/gl-build; do cp -a "$t/usr/." /usr/; done
ldconfig
rm -rf /build/volk /build/volk-build /build/vt
mkdir -p /build/volk /build/vt
tar xzf /dl/volk-vulkan-sdk-1.4.309.0.tar.gz -C /build/volk --strip-components=1
cmake -S /build/volk -B /build/volk-build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DVOLK_INSTALL=ON > /out/volk-configure.log 2>&1 || { tail -40 /out/volk-configure.log; exit 1; }
cmake --build /build/volk-build -j"$J" >> /out/volk-configure.log 2>&1 || { tail -40 /out/volk-configure.log; exit 1; }
cmake --install /build/volk-build >> /out/volk-configure.log 2>&1 || { tail -40 /out/volk-configure.log; exit 1; }
tar xzf /dl/Vulkan-Tools-vulkan-sdk-1.4.309.0.tar.gz -C /build/vt --strip-components=1
cd /build/vt
CFLAGS="-O2 $CPU -mno-outline-atomics -pipe"
CXXFLAGS="$CFLAGS"
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DCMAKE_C_FLAGS="$CFLAGS" \
  -DCMAKE_CXX_FLAGS="$CXXFLAGS" \
  -DBUILD_VULKANINFO=ON \
  -DBUILD_CUBE=ON \
  -DCUBE_WSI_SELECTION=DISPLAY \
  -DBUILD_WSI_DISPLAY_SUPPORT=ON \
  -DBUILD_WSI_XCB_SUPPORT=OFF \
  -DBUILD_WSI_XLIB_SUPPORT=OFF \
  -DBUILD_WSI_WAYLAND_SUPPORT=OFF \
  -DBUILD_WSI_DIRECTFB_SUPPORT=OFF \
  -DBUILD_ICD=OFF \
  -DBUILD_TESTS=OFF > /out/configure.log 2>&1 || { tail -40 /out/configure.log; exit 1; }
cmake --build build -j"$J" --target vulkaninfo vkcube > /out/make.log 2>&1 || { tail -60 /out/make.log; exit 1; }
cp build/vulkaninfo/vulkaninfo /out/vulkaninfo
cp build/cube/vkcube /out/vkcube
strip -s /out/vulkaninfo /out/vkcube
cp LICENSE.txt /out/LICENSE-vulkan-tools.txt
ls -lh /out/vulkaninfo /out/vkcube
