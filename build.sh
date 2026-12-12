#!/bin/bash
# Builds the package in build/. Run in air/OS, on arm64.
set -Eeuo pipefail
trap 'echo "failed at line $LINENO: $BASH_COMMAND; its log may be in build/" >&2' ERR
cd "$(dirname "$0")"
ROOT=$PWD
WORK=$ROOT/build
STAGE=$WORK/stage
TOOLS=$WORK/tools
JOBS=$(nproc 2>/dev/null || echo 4)
[ "$(getarch)" = arm64 ] || { echo "only on arm64, so far" >&2; exit 1; }

# Over ssh there is no LIBRARY_PATH, and a program a build starts may need it.
set +u; . /boot/system/boot/SetupEnvironment; set -u

# What is built, and what Mesa is built with: air/OS has no meson or ninja,
# and its bison is a Linux program (airos-works/haiku#342).
while read -r url sum name; do
	[ ! -d "$WORK/$name" ] || continue
	echo "fetching $name"
	mkdir -p "$WORK/$name.part"
	curl -fsSL -o "$WORK/$name.archive" "$url"
	echo "$sum  $WORK/$name.archive" | sha256sum -c --quiet
	tar -xf "$WORK/$name.archive" -C "$WORK/$name.part" --strip-components 1
	[ "$name" != mesa ] || patch -s -p1 -d "$WORK/mesa.part" < mesa.patch
	rm "$WORK/$name.archive"
	mv "$WORK/$name.part" "$WORK/$name"
done < sources

rm -rf "$STAGE"
mkdir -p "$STAGE" "$TOOLS/bin" "$TOOLS/pc"
command -v flex > /dev/null || pkgman install -y flex

# An add-on laid out for the 64 KiB pages gcc takes is refused by the kernel,
# whose pages are 4 KiB.
echo "building the driver"
ADD_ONS=$STAGE/add-ons/kernel/drivers/graphics
H=/boot/system/develop/headers/private
mkdir -p "$ADD_ONS"
g++ -D_KERNEL_MODE -O2 -Wall -Wno-multichar -fno-exceptions -fno-rtti \
	-fno-strict-aliasing -fno-asynchronous-unwind-tables \
	-fno-stack-protector -mno-outline-atomics -ftls-model=local-exec -fPIC \
	-Idriver -Idriver/config \
	-I$H{,/kernel,/kernel/arch/arm64,/system,/system/arch/arm64,/shared,/drivers,/graphics,/graphics/common,/virtio,/kernel/util,/kernel/boot/platform/efi,/kernel/platform/efi} \
	-c driver/virtio_gpu.cpp -o "$WORK/driver.o"
g++ -shared -nostdlib -z max-page-size=0x1000 -z norelro -z noexecstack \
	-Xlinker -soname=virtio_gpu_3d -o "$ADD_ONS/virtio_gpu_3d" "$WORK/driver.o" \
	/boot/system/develop/lib/_KERNEL_ -lgcc

if [ ! -x "$TOOLS/bin/bison" ]; then
	echo "building bison"
	(cd "$WORK/bison" && ./configure --prefix="$TOOLS" --disable-nls \
		--build=aarch64-unknown-haiku && make -j"$JOBS" && make install) \
		> "$WORK/bison.log" 2>&1
fi
if [ ! -x "$TOOLS/bin/ninja" ]; then
	echo "building ninja"
	(cd "$WORK/ninja" && python3.12 configure.py --bootstrap \
		&& cp ninja "$TOOLS/bin/") > "$WORK/ninja.log" 2>&1
fi
ln -sf "$(command -v python3.12)" "$TOOLS/bin/python3"
export PATH=$TOOLS/bin:$PATH
export PYTHONPATH=$WORK/mako:$WORK/markupsafe/src:$WORK/pyyaml/lib:$WORK/packaging/src
cat > "$TOOLS/pc/libglvnd.pc" <<PC
prefix=/boot/system
datadir=/boot/system/data
Name: libglvnd
Description: the GL dispatch air/OS has
Version: 1.7.0
Cflags: -I$WORK/libglvnd/include
Libs:
PC
export PKG_CONFIG_PATH=$TOOLS/pc:/boot/system/develop/lib/pkgconfig

echo "building Mesa, which takes some ten minutes"
cd "$WORK/mesa"
if [ ! -f out/build.ninja ]; then
	python3.12 "$WORK/meson/meson.py" setup out . --prefix=/boot/system \
		--libdir=lib --buildtype=release --wrap-mode=nofallback \
		-Dplatforms=haiku -Dgallium-drivers=virgl,softpipe \
		'-Dvulkan-drivers=[]' -Dgles1=disabled -Dgles2=enabled -Dopengl=true \
		-Degl=enabled -Dglvnd=enabled -Dglx=disabled -Dgbm=disabled \
		-Dllvm=disabled -Dgallium-va=disabled -Dexpat=disabled \
		-Dxmlconfig=disabled -Dzstd=disabled -Dzlib=disabled \
		-Dshader-cache=disabled -Dspirv-tools=disabled -Dvalgrind=disabled \
		-Dbuild-tests=false '-Dtools=[]' > "$WORK/configure.log" 2>&1
fi
ninja -C out src/egl/libEGL_mesa.so.0.0.0 > "$WORK/mesa.log" 2>&1

# A name of its own, as air/OS's Mesa may be in the same program.
mkdir -p "$STAGE"/{lib,data/virtio_gpu_3d,boot/post-install,boot/pre-uninstall}
strip -o "$STAGE/lib/libEGL_mesa_virgl.so.0" out/src/egl/libEGL_mesa.so.0.0.0
chmod 755 "$STAGE/lib/libEGL_mesa_virgl.so.0"
cd "$ROOT/data"
cp 05_mesa_virgl.json "$STAGE/data/virtio_gpu_3d/"
cp install.sh "$STAGE/boot/post-install/virtio_gpu_3d.sh"
cp uninstall.sh "$STAGE/boot/pre-uninstall/virtio_gpu_3d.sh"
chmod 755 "$STAGE"/boot/*/virtio_gpu_3d.sh
cp PackageInfo "$STAGE/.PackageInfo"
VERSION=$(awk '$1 == "version" { print $2 }' PackageInfo)
PACKAGE=$WORK/virtio_gpu_3d-$VERSION-arm64.hpkg
rm -f "$PACKAGE"
cd "$STAGE" && package create -q "$PACKAGE"
ls -l "$PACKAGE"
