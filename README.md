# virtio-gpu-3d

3D for [air/OS](https://airos.works) in QEMU: its programs draw OpenGL on the
GPU of the computer QEMU runs on.

![GLTeapot and GLInfo in air/OS, drawn by an Apple M4 Pro](teapot.png)

**This is version 0.1.** It runs GLTeapot, Half-Life and Xonotic on a Mac with
Apple silicon, and has not been tried on anything else.

## What it needs

- air/OS for arm64, as QEMU's guest.
- A QEMU with a 3D virtio-gpu. Homebrew's on a Mac has none;
  [samu-k's](https://github.com/Samu-K/homebrew-tap) has, and is what this is
  tried with. Start it with

  ```sh
  -device virtio-gpu-gl-pci -display cocoa,gl=es
  ```

  On Linux, QEMU's own should do, with `-display gtk,gl=on`: say if you try it.

## Install

There is no package to download yet. In air/OS:

```sh
git clone https://github.com/sente-os/virtio-gpu-3d
cd virtio-gpu-3d
./build.sh
pkgman install build/virtio_gpu_3d-*.hpkg
```

Then restart. GLInfo, in Applications, shows `virgl` once it works.
`pkgman uninstall virtio_gpu_3d` puts everything back.

## What works, and what does not

- OpenGL 2.1 and OpenGL ES 3.0, which is what QEMU offers on a Mac.
- No Vulkan, and no OpenGL 3 or 4, which Blender and newer games want.
- No S3TC textures. Games that want them fall back or look wrong.
- A fast scene flies and a heavy one does not yet: Xonotic is slow.

## How it works

`driver/` is air/OS's own virtio-gpu driver with 3D added. `mesa.patch` has
Mesa's virgl, the driver QEMU's 3D is made for, use it. A program's OpenGL goes
through the two to QEMU, which draws it and gives the picture back.

The driver takes the screen over from air/OS's, which stays and serves if this
one does not load. Where QEMU offers no 3D, air/OS's own Mesa draws, as before.

## Licence

MIT. The driver is Haiku's and air/OS's, and Mesa its contributors': see each
file.
