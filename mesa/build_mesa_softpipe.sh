#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Cross-compile Mesa 18.3.6 (Gallium Softpipe), Wayland 1.16, libdrm 2.4.97,
# and open-connect-sim guest helpers strictly targeting CMU armel glibc-2.11.
set -euo pipefail

WORK="${WORK:-/work}"
DL="$WORK/dl"
SYSROOT="$WORK/sysroot"
SRC="$WORK/src"
PREFIX=/opt/cmu-lab-gl
STAGE="$WORK/stage"
JOBS="${JOBS:-$(nproc)}"
GUEST_HELPERS_ONLY="${GUEST_HELPERS_ONLY:-0}"

rm -rf "$SYSROOT" "$SRC" "$STAGE"
mkdir -p "$SYSROOT" "$SRC" "$STAGE$PREFIX/lib/pkgconfig" "$STAGE$PREFIX/bin"

echo "=== 1. Assemble Debian Squeeze armel glibc-2.11 sysroot ==="
for deb in "$DL"/*_armel.deb; do
    dpkg-deb -x "$deb" "$SYSROOT"
done

python3 - "$SYSROOT" <<'PYEOF'
import os, sys
root = os.path.abspath(sys.argv[1])
fixed = 0
for dirpath, _, filenames in os.walk(root):
    for fn in filenames:
        p = os.path.join(dirpath, fn)
        if fn.endswith(".la") and not os.path.islink(p):
            os.remove(p)
            continue
        if os.path.islink(p):
            target = os.readlink(p)
            if target.startswith("/"):
                abs_target = os.path.join(root, target.lstrip("/"))
                rel_target = os.path.relpath(abs_target, dirpath)
                os.unlink(p)
                os.symlink(rel_target, p)
                fixed += 1
print(f"Fixed {fixed} absolute symlinks in sysroot")

mc = os.path.join(root, "usr/include/bits/mathcalls.h")
txt = open(mc).read()
for pat in [
    "__MATHDECL_1 (int,isinf,, (_Mdouble_ __value)) __attribute__ ((__const__));",
    "__MATHDECL_1 (int,isnan,, (_Mdouble_ __value)) __attribute__ ((__const__));",
]:
    assert pat in txt, f"missing {pat}"
    txt = txt.replace(pat, f"#if !defined(__cplusplus) || __cplusplus < 201103L\n{pat}\n#endif")
open(mc, "w").write(txt)
PYEOF

# Link strictly against the user's CMU runtime libffi/libstdc++/libgcc_s ABI
for pair in \
  "usr/lib/libffi.so.6.0.1:usr/lib/libffi.so.6:usr/lib/libffi.so" \
  "usr/lib/libstdc++.so.6.0.14:usr/lib/libstdc++.so.6:usr/lib/libstdc++.so" \
  "lib/libgcc_s.so.1::lib/libgcc_s.so"; do
    IFS=: read -r src soname link <<< "$pair"
    if [ ! -f "/ro_rootfs/$src" ]; then
        echo "ERROR: missing /ro_rootfs/$src from user firmware rootfs" >&2
        exit 1
    fi
    cp "/ro_rootfs/$src" "$SYSROOT/$src"
    base=$(basename "$src")
    [ -n "$soname" ] && ln -sf "$base" "$SYSROOT/$soname"
    [ -n "$link" ] && ln -sf "$base" "$SYSROOT/$link"
done

if [ -f "$SYSROOT/lib/libz.so.1" ]; then ln -sf ../../lib/libz.so.1 "$SYSROOT/usr/lib/libz.so"; fi

mkdir -p "$SYSROOT/usr/lib/pkgconfig"
cat > "$SYSROOT/usr/lib/pkgconfig/expat.pc" <<'EOF'
prefix=/usr
exec_prefix=${prefix}
libdir=${exec_prefix}/lib
includedir=${prefix}/include
Name: expat
Description: expat XML parser
Version: 2.0.1
Libs: -L${libdir} -lexpat
Cflags: -I${includedir}
EOF

cat > "$SYSROOT/usr/lib/pkgconfig/zlib.pc" <<'EOF'
prefix=/usr
exec_prefix=${prefix}
libdir=${exec_prefix}/lib
includedir=${prefix}/include
Name: zlib
Description: zlib compression library
Version: 1.2.3.4
Libs: -L${libdir} -lz
Cflags: -I${includedir}
EOF

cat > "$SYSROOT/usr/lib/pkgconfig/libffi.pc" <<'EOF'
prefix=/usr
exec_prefix=${prefix}
libdir=${exec_prefix}/lib
includedir=${prefix}/include
Name: libffi
Description: Foreign Function Interface
Version: 3.0.9
Libs: -L${libdir} -lffi
Cflags: -I${includedir}
EOF

GCC_INC=$(arm-linux-gnueabi-gcc -print-file-name=include)
mkdir -p "$WORK/bin"
cat > "$WORK/bin/arm-cmu-gcc" <<EOF
#!/usr/bin/env bash
exec arm-linux-gnueabi-gcc --sysroot="$SYSROOT" -nostdinc -isystem "$GCC_INC" -isystem "$SYSROOT/usr/include" -isystem "$SYSROOT/usr/include/arm-linux-gnueabi" -march=armv7-a -mfpu=vfpv3 -mfloat-abi=softfp -fPIC -L"$SYSROOT/usr/lib" -L"$SYSROOT/lib" "\$@"
EOF
cat > "$WORK/bin/arm-cmu-g++" <<EOF
#!/usr/bin/env bash
exec arm-linux-gnueabi-g++ --sysroot="$SYSROOT" -nostdinc -isystem /usr/arm-linux-gnueabi/include/c++/12 -isystem /usr/arm-linux-gnueabi/include/c++/12/arm-linux-gnueabi -isystem /usr/arm-linux-gnueabi/include/c++/12/backward -isystem "$GCC_INC" -isystem "$SYSROOT/usr/include" -isystem "$SYSROOT/usr/include/arm-linux-gnueabi" -march=armv7-a -mfpu=vfpv3 -mfloat-abi=softfp -fPIC -D_GLIBCXX_USE_CXX11_ABI=0 -fno-sized-deallocation -L"$SYSROOT/usr/lib" -L"$SYSROOT/lib" "\$@"
EOF
chmod +x "$WORK/bin/arm-cmu-gcc" "$WORK/bin/arm-cmu-g++"
export PATH="$WORK/bin:$PATH"

echo "=== 2. Build host + target wayland-1.16.0 ==="
tar -xf "$DL/wayland-1.16.0.tar.xz" -C "$SRC"
mkdir -p "$SRC/wayland-host-build" "$SRC/wayland-target-build"
(
  cd "$SRC/wayland-host-build"
  CC=gcc CFLAGS="-O2" LDFLAGS="" \
  "$SRC/wayland-1.16.0/configure" \
    --prefix="$WORK/host" --disable-documentation --disable-dtd-validation --disable-libraries
  make -j"$JOBS" wayland-scanner
  cp wayland-scanner "$WORK/bin/wayland-scanner"
)

(
  cd "$SRC/wayland-target-build"
  PKG_CONFIG_SYSROOT_DIR="" PKG_CONFIG_PATH="$SYSROOT/usr/lib/pkgconfig" \
  PKG_CONFIG_LIBDIR="$SYSROOT/usr/lib/pkgconfig" \
  CC="arm-cmu-gcc" CXX="arm-cmu-g++" \
  CFLAGS="-O2 -I$SYSROOT/usr/include" CXXFLAGS="-O2 -I$SYSROOT/usr/include" \
  LDFLAGS="-L$SYSROOT/usr/lib -L$SYSROOT/lib -lrt" \
  "$SRC/wayland-1.16.0/configure" \
    --host=arm-linux-gnueabi --prefix="$PREFIX" \
    --disable-documentation --disable-dtd-validation --with-host-scanner \
    --enable-shared --disable-static
  make -j"$JOBS"
  make DESTDIR="$STAGE" install
)

echo "=== 3. Install wayland-protocols-1.17 ==="
tar -xf "$DL/wayland-protocols-1.17.tar.xz" -C "$SRC"
(
  cd "$SRC/wayland-protocols-1.17"
  ./configure --prefix="$PREFIX"
  make -j"$JOBS"
  make DESTDIR="$STAGE" install
)

mkdir -p "$SYSROOT$PREFIX"
cp -a "$STAGE$PREFIX"/* "$SYSROOT$PREFIX/"
cp -f "$WORK/bin/wayland-scanner" "$SYSROOT$PREFIX/bin/wayland-scanner"

cat > "$WORK/cmu_cxx_compat.c" <<'CEOF'
#include <stdlib.h>
__attribute__((visibility("hidden"), noreturn))
void __cxa_throw_bad_array_new_length(void) { abort(); }
CEOF
arm-cmu-gcc -O2 -c "$WORK/cmu_cxx_compat.c" -o "$WORK/cmu_cxx_compat.o"

cat > "$WORK/arm-cmu-cross.ini" <<EOF
[binaries]
c = '$WORK/bin/arm-cmu-gcc'
cpp = '$WORK/bin/arm-cmu-g++'
ar = 'arm-linux-gnueabi-ar'
strip = 'arm-linux-gnueabi-strip'
pkgconfig = 'pkg-config'
wayland-scanner = '$WORK/bin/wayland-scanner'

[properties]
sys_root = '$SYSROOT'
pkg_config_libdir = ['$SYSROOT$PREFIX/lib/pkgconfig', '$SYSROOT$PREFIX/share/pkgconfig', '$SYSROOT/usr/lib/pkgconfig']
c_args = ['-O2', '-I$SYSROOT$PREFIX/include']
cpp_args = ['-O2', '-I$SYSROOT$PREFIX/include']
c_link_args = ['-L$SYSROOT$PREFIX/lib', '-Wl,-rpath-link,$SYSROOT$PREFIX/lib', '-Wl,-rpath,$PREFIX/lib', '-lrt']
cpp_link_args = ['$WORK/cmu_cxx_compat.o', '-L$SYSROOT$PREFIX/lib', '-Wl,-rpath-link,$SYSROOT$PREFIX/lib', '-Wl,-rpath,$PREFIX/lib', '-lrt']

[host_machine]
system = 'linux'
cpu_family = 'arm'
cpu = 'armv7-a'
endian = 'little'
EOF

if [ "$GUEST_HELPERS_ONLY" != "1" ]; then
echo "=== 4. Build libdrm-2.4.97 ==="
tar -xf "$DL/libdrm-2.4.97.tar.bz2" -C "$SRC"
(
  cd "$SRC/libdrm-2.4.97"
  meson setup build --cross-file "$WORK/arm-cmu-cross.ini" --prefix="$PREFIX" \
    -Dintel=false -Dradeon=false -Damdgpu=false -Dnouveau=false \
    -Dvmwgfx=false -Domap=false -Dexynos=false -Dfreedreno=false \
    -Dtegra=false -Dvc4=false -Detnaviv=false \
    -Dcairo-tests=false -Dman-pages=false -Dvalgrind=false -Dlibkms=false
  ninja -C build -j"$JOBS"
  DESTDIR="$STAGE" ninja -C build install
  cp -a "$STAGE$PREFIX"/* "$SYSROOT$PREFIX/"
)

echo "=== 5. Build mesa-18.3.6 (Gallium Softpipe + integer 2D quad fast path) ==="
tar -xf "$DL/mesa-18.3.6.tar.xz" -C "$SRC"
(
  cd "$SRC/mesa-18.3.6"
  if [ -f /mesa_patches/softpipe-2d-fastpath.patch ]; then
      patch -p1 < /mesa_patches/softpipe-2d-fastpath.patch
  fi
  python3 - <<'PYEOF'
import re
for p in ["src/mapi/glapi/gen/gl_XML.py", "src/mapi/glapi/gen/glX_XML.py"]:
    s = open(p).read()
    s = re.sub(r"(\w+)\.getchildren\(\)", r"list(\1)", s)
    open(p, "w").write(s)
PYEOF
  meson setup build --cross-file "$WORK/arm-cmu-cross.ini" --prefix="$PREFIX" \
    -Dbuildtype=release -Dplatforms=wayland -Dgallium-drivers=swrast \
    -Ddri-drivers= -Dvulkan-drivers= -Dllvm=false \
    -Degl=true -Dgles1=false -Dgles2=true -Dopengl=true -Dshared-glapi=true \
    -Dglx=disabled -Dgbm=false -Dglvnd=false -Dshader-cache=false \
    -Ddri-search-path="$PREFIX/lib/dri"
  ninja -C build -j"$JOBS"
  DESTDIR="$STAGE" ninja -C build install
)
fi

cd "$STAGE$PREFIX/lib"
[ -f libwayland-egl.so.1 ] && ln -sf libwayland-egl.so.1 libwayland-egl.so.0

echo "=== 6. Build guest helpers (cmu-input-bridge, cmu-wait-opera, cmu-exec-agent, libcmu-mmui-nowatchdog) ==="
if [ -f /guest_src/cmu-input-bridge.c ]; then
    arm-cmu-gcc -O2 -Wall -Wextra /guest_src/cmu-input-bridge.c -o "$STAGE$PREFIX/bin/cmu-input-bridge"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/bin/cmu-input-bridge"
fi
if [ -f /guest_src/cmu-wait-opera.c ]; then
    arm-cmu-gcc -O2 -Wall -Wextra /guest_src/cmu-wait-opera.c -o "$STAGE$PREFIX/bin/cmu-wait-opera"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/bin/cmu-wait-opera"
fi
if [ -f /guest_src/cmu-exec-agent.c ]; then
    arm-cmu-gcc -O2 -Wall -Wextra /guest_src/cmu-exec-agent.c -o "$STAGE$PREFIX/bin/cmu-exec-agent"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/bin/cmu-exec-agent"
fi
if [ -f /guest_src/cmu-mmui-nowatchdog.c ]; then
    arm-cmu-gcc -O2 -fno-builtin-exit -Wall -Wextra -shared -fPIC /guest_src/cmu-mmui-nowatchdog.c -ldl -o "$STAGE$PREFIX/lib/libcmu-mmui-nowatchdog.so"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/lib/libcmu-mmui-nowatchdog.so"
fi
if [ -f /guest_src/cmu-viv2d-fast.c ]; then
    arm-cmu-gcc -O2 -Wall -Wextra -pthread -shared -fPIC /guest_src/cmu-viv2d-fast.c -ldl -o "$STAGE$PREFIX/lib/libcmu-viv2d-fast.so"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/lib/libcmu-viv2d-fast.so"
fi
if [ -f /guest_src/cmu-fastmem.c ]; then
    arm-cmu-gcc -O2 -Wall -Wextra -fno-builtin-memcpy -fno-builtin-memmove -fno-builtin-memset -fno-tree-loop-distribute-patterns -shared -fPIC /guest_src/cmu-fastmem.c -ldl -o "$STAGE$PREFIX/lib/libcmu-fastmem.so"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/lib/libcmu-fastmem.so"
fi
if [ -f /guest_src/cmu-user-compat.c ]; then
    arm-cmu-gcc -O2 -Wall -Wextra -shared -fPIC /guest_src/cmu-user-compat.c -lrt -ldl -o "$STAGE$PREFIX/lib/libcmu-user-compat.so"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/lib/libcmu-user-compat.so"
fi
if [ -d /guest_src/hostgl ]; then
    mkdir -p "$STAGE$PREFIX/hostgl"
    arm-cmu-gcc -O2 -Wall -Wextra /guest_src/hostgl/cmu-hostgl-probe.c -o "$STAGE$PREFIX/bin/cmu-hostgl-probe"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/bin/cmu-hostgl-probe"
    arm-cmu-gcc -O2 -Wall -Wextra -shared -fPIC -Wl,-soname,libwayland-egl.so.0 \
      /guest_src/hostgl/libwayland-egl.c -o "$STAGE$PREFIX/hostgl/libwayland-egl.so.0"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/hostgl/libwayland-egl.so.0"
    arm-cmu-gcc -O2 -Wall -Wextra -pthread -shared -fPIC -Wl,-soname,libGLESv2.so.2 \
      /guest_src/hostgl/libgles2_hostgl.c -o "$STAGE$PREFIX/hostgl/libGLESv2.so.2"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/hostgl/libGLESv2.so.2"
    ln -sf libGLESv2.so.2 "$STAGE$PREFIX/hostgl/libGLESv2.so"
    arm-cmu-gcc -O2 -Wall -Wextra -pthread -shared -fPIC -Wl,-soname,libEGL.so.1 \
      -I"$STAGE$PREFIX/include" -L"$STAGE$PREFIX/hostgl" -L"$STAGE$PREFIX/lib" \
      /guest_src/hostgl/libegl_hostgl.c -lGLESv2 -lwayland-client -ldl \
      -o "$STAGE$PREFIX/hostgl/libEGL.so.1"
    arm-linux-gnueabi-strip "$STAGE$PREFIX/hostgl/libEGL.so.1"
    ln -sf libEGL.so.1 "$STAGE$PREFIX/hostgl/libEGL.so"
fi

echo "=== 7. Audit ABI (<= GLIBC_2.11, <= GLIBCXX_3.4.14) ==="
BAD_VER=0
for f in libEGL.so.1 libGLESv2.so.2 libglapi.so.0 libwayland-egl.so.0 libwayland-client.so.0 libdrm.so.2 libcmu-mmui-nowatchdog.so libcmu-viv2d-fast.so libcmu-fastmem.so libcmu-user-compat.so dri/swrast_dri.so ../bin/cmu-input-bridge ../bin/cmu-wait-opera ../bin/cmu-exec-agent ../bin/cmu-hostgl-probe ../hostgl/libEGL.so.1 ../hostgl/libGLESv2.so.2 ../hostgl/libwayland-egl.so.0; do
    [ -f "$f" ] || continue
    VERS=$(arm-linux-gnueabi-readelf -V "$f" | grep -E 'Name: GLIBC|Name: GLIBCXX|Name: CXXABI|Name: GCC' | sort -u || true)
    if echo "$VERS" | grep -qE 'Name: GLIBC_2\.(1[2-9]|[2-9][0-9])|Name: GLIBCXX_3\.4\.(1[5-9]|[2-9][0-9])'; then
        echo "ERROR: $f references ABI newer than CMU!" >&2
        BAD_VER=1
    fi
done
[ "$BAD_VER" -eq 0 ]
echo "=== BUILD COMPLETE (ALL ABI CHECKS PASSED) ==="
