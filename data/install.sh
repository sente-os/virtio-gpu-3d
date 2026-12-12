#!/bin/sh
# Has libglvnd try this Mesa before air/OS's own, which is in the same folder.
vendors=/boot/system/non-packaged/add-ons/opengl/egl_vendor.d
mkdir -p $vendors
ln -sfn /boot/system/data/virtio_gpu_3d/05_mesa_virgl.json $vendors/
