/*
 * Distributed under the terms of the MIT License.
 */
#ifndef _VIRTIO_GPU_3D_H
#define _VIRTIO_GPU_3D_H

/*	3D on /dev/graphics/virtio/0, for Mesa's virgl. Each open file that uses it
	is a context of the host's, with resources of its own. A resource is named
	by the host's id for it, which is also what virgl's commands name it by. */

#include <Drivers.h>
#include <SupportDefs.h>

enum {
	VIRTIO_GPU_3D_GET_CAPS = B_DEVICE_OP_CODES_END + 0x7700,
	VIRTIO_GPU_3D_CREATE,
	VIRTIO_GPU_3D_CLOSE,		// virtio_gpu_3d_handle
	VIRTIO_GPU_3D_MAP,			// virtio_gpu_3d_handle; unmap with delete_area()
	VIRTIO_GPU_3D_TO_HOST,		// virtio_gpu_3d_transfer
	VIRTIO_GPU_3D_FROM_HOST,	// virtio_gpu_3d_transfer
	VIRTIO_GPU_3D_WAIT,			// virtio_gpu_3d_handle
	VIRTIO_GPU_3D_SUBMIT,
};

struct virtio_gpu_3d_caps {
	uint32	id;			// in: 1 or 2
	uint32	version;	// in
	uint32	size;		// in: room at address; out: the caps' size
	uint32	pad;
	uint64	address;
};

struct virtio_gpu_3d_create {
	uint32	target, format, bind;
	uint32	width, height, depth;
	uint32	array_size, last_level, nr_samples, flags;
	uint32	size;		// bytes of memory behind it
	uint32	handle;		// out
};

#define VIRTIO_GPU_3D_NO_WAIT	1	// B_BUSY instead of waiting

struct virtio_gpu_3d_handle {
	uint32	handle;
	uint32	flags;
	uint64	address;	// out: of MAP
};

struct virtio_gpu_3d_transfer {
	uint32	handle;
	uint32	x, y, z, w, h, d;
	uint32	level, stride, layer_stride;
	uint64	offset;
};

struct virtio_gpu_3d_submit {
	uint64	commands;	// address
	uint64	handles;	// address of handle_count uint32: what the commands use
	uint32	size;		// bytes of commands
	uint32	handle_count;
};

#endif
