# AGENTS.md

This repository is in C++, C and shell: a package of 3D for air/OS in QEMU.
`README.md` says what it does, and for whom.

| File | What it is |
|---|---|
| `driver/virtio_gpu.cpp` | the kernel driver: air/OS's, with 3D added |
| `driver/virtio_gpu_3d.h` | its ioctls, which Mesa's patch has a copy of |
| `driver/config/` | headers the kernel's need and air/OS does not ship |
| `mesa.patch` | virgl's winsys over those ioctls, in Mesa as air/OS forks it |
| `sources` | what `build.sh` fetches: a URL, a SHA-256 and a folder a line |
| `data/` | what else goes in the package |

## Rules

- **The driver keeps a name of its own**, and asks for the device more than
  air/OS's does, so that air/OS's still serves where this one cannot.
- **Where there is no 3D, nothing changes**: `__egl_Main` refuses, and air/OS's
  Mesa draws.
- **An ioctl changed in `driver/virtio_gpu_3d.h` is changed in `mesa.patch`**,
  and the package takes the next version.
- **The host's interrupts can be lost**, as air/OS's bus manager has them off
  while it handles one: the driver looks for answers regularly too.
- **The screen is sent by the rows that changed.** Sending the whole of it
  stalled QEMU, which copies it on its main thread.

`./build.sh` runs in air/OS. A change is tried by installing the package and
starting the guest afresh, then GLInfo, GLTeapot and a game.
