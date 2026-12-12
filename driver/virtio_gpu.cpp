/*
 * Copyright 2023, Jérôme Duval, jerome.duval@gmail.com.
 * Distributed under the terms of the MIT License.
 */


#include <new>

#include <graphic_driver.h>

#include <condition_variable.h>
#include <lock.h>
#include <team.h>
#include <vm/vm.h>
#include <virtio.h>
#include <virtio_info.h>

#include <util/AutoLock.h>

#include "viogpu.h"
#include "virtio_gpu_3d.h"


#define VIRTIO_GPU_DRIVER_MODULE_NAME "drivers/graphics/virtio_gpu_3d/driver_v1"
#define VIRTIO_GPU_DEVICE_MODULE_NAME "drivers/graphics/virtio_gpu_3d/device_v1"
#define VIRTIO_GPU_DEVICE_ID_GENERATOR	"virtio_gpu/device_id"


typedef struct {
	device_node*			node;
	::virtio_device			virtio_device;
	virtio_device_interface*	virtio;

	uint64 					features;

	::virtio_queue			controlQueue;
	mutex					commandLock;
		// the display's state
	mutex					lock;
		// the control queue, the requests in it and the 3D resources
	ConditionVariable		completed;
		// notified under lock, whenever requests complete
	sem_id					interruptSem;
	thread_id				reaper;
	int32					reaperRunning;
	struct virtio_gpu_request* dead;
	uint64					fenceId;
	struct virtio_gpu_bo**	bos;
	uint32					nextBo;
	uint32					nextContext;
	uint32					errors;
	area_id					shadowArea;
	uint8*					shadow;
		// the frame buffer as the host was last sent it

	::virtio_queue			cursorQueue;

	uint32					displayResourceId;
	uint32					nextResourceId;
	mutex					openLock;
	int32					openCount;
	area_id					framebufferArea;
	uint32					displayWidth;
	uint32					displayHeight;

	thread_id				updateThread;
	int32					updateThreadRunning;

	area_id					sharedArea;
	virtio_gpu_shared_info* sharedInfo;
} virtio_gpu_driver_info;


typedef struct {
	virtio_gpu_driver_info*		info;
	uint32						context;
		// the host's, or 0 before its first use of 3D
} virtio_gpu_handle;


// Ids of resources: the display's are below, the 3D ones from here up.
#define VIRTIO_GPU_FIRST_BO		0x100
#define VIRTIO_GPU_BO_COUNT		0x10000
#define VIRTIO_GPU_MAX_BO_SIZE	(512 * 1024 * 1024)
#define VIRTIO_GPU_MAX_SUBMIT	(512 * 1024)
#define VIRTIO_GPU_TIMEOUT		10000000


struct virtio_gpu_bo {
	uint32				id;
	virtio_gpu_handle*	file;	// NULL once closed
	area_id				area;
	size_t				size;
	int32				users;	// the open file and the requests that use it
	int32				busy;	// the requests whose end WAIT waits for
};


// A command in the control queue, until the host has answered it.
struct virtio_gpu_request {
	virtio_gpu_request*	next;
	bool				waited;
	bool				done;
	uint32				commandType;
	struct virtio_gpu_ctrl_hdr* response;
	uint32				boCount;
	virtio_gpu_bo**		bos;
	uint8				data[0];
};


#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <fs/devfs.h>

#define ROUND_TO_PAGE_SIZE(x) (((x) + (B_PAGE_SIZE) - 1) & ~((B_PAGE_SIZE) - 1))


#define DEVICE_NAME				"virtio_gpu"
#define ACCELERANT_NAME	"virtio_gpu.accelerant"
//#define TRACE_VIRTIO_GPU
#ifdef TRACE_VIRTIO_GPU
#	define TRACE(x...) dprintf(DEVICE_NAME ": " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...)			dprintf("\33[33m" DEVICE_NAME ":\33[0m " x)
#define CALLED() 			TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


static device_manager_info* sDeviceManager;


static void virtio_gpu_vqwait(void* driverCookie, void* cookie);


const char*
get_feature_name(uint64 feature)
{
	switch (feature) {
		case VIRTIO_GPU_F_VIRGL:
			return "virgl";
		case VIRTIO_GPU_F_EDID:
			return "edid";
		case VIRTIO_GPU_F_RESOURCE_UUID:
			return "res_uuid";
		case VIRTIO_GPU_F_RESOURCE_BLOB:
			return "res_blob";
	}
	return NULL;
}



// lock is held. A resource nothing uses any more goes with the request that
// was its last user, outside the lock.
static area_id
virtio_gpu_put_bo(virtio_gpu_driver_info* info, virtio_gpu_bo* bo)
{
	if (--bo->users > 0)
		return -1;
	area_id area = bo->area;
	info->bos[bo->id] = NULL;
	free(bo);
	return area;
}


static void
virtio_gpu_free_requests(virtio_gpu_request* request)
{
	while (request != NULL) {
		virtio_gpu_request* next = request->next;
		for (uint32 i = 0; i < request->boCount; i++) {
			area_id area = (area_id)(addr_t)request->bos[i];
			if (area >= 0)
				delete_area(area);
		}
		free(request->bos);
		free(request);
		request = next;
	}
}


// lock is held. Takes the host's answers from the queue.
static void
virtio_gpu_reap(virtio_gpu_driver_info* info)
{
	bool any = false;
	void* cookie;
	while (info->virtio->queue_dequeue(info->controlQueue, &cookie, NULL)) {
		virtio_gpu_request* request = (virtio_gpu_request*)cookie;
		any = true;
		if (request->response->type >= VIRTIO_GPU_RESP_ERR_UNSPEC && info->errors < 50) {
			info->errors++;
			ERROR("command %#" B_PRIx32 " of context %" B_PRIu32 " failed: %#" B_PRIx32 "\n",
				request->commandType, ((virtio_gpu_ctrl_hdr*)request->data)->ctx_id,
				request->response->type);
		}
		for (uint32 i = 0; i < request->boCount; i++) {
			request->bos[i]->busy--;
			request->bos[i] = (virtio_gpu_bo*)(addr_t)virtio_gpu_put_bo(info, request->bos[i]);
		}
		request->done = true;
		if (!request->waited) {
			request->next = info->dead;
			info->dead = request;
		}
	}
	if (any)
		info->completed.NotifyAll();
}


// An interrupt says that there are answers, but one can be lost: the bus
// manager has them off while it handles one. So this looks regularly too.
static status_t
virtio_gpu_reaper(void* _info)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_info;
	while (atomic_get(&info->reaperRunning) != 0) {
		acquire_sem_etc(info->interruptSem, 1, B_RELATIVE_TIMEOUT, 10000);
		mutex_lock(&info->lock);
		virtio_gpu_reap(info);
		virtio_gpu_request* dead = info->dead;
		info->dead = NULL;
		mutex_unlock(&info->lock);
		virtio_gpu_free_requests(dead);
	}
	return B_OK;
}


// lock is held, and let go of while this waits. Queues a command, after those
// queued before it; bos, which is freed, are those WAIT waits for it on. With a
// response to fill it waits for the host's answer.
static status_t
virtio_gpu_queue(virtio_gpu_driver_info* info, const void* command, size_t commandSize,
	const void* payload, size_t payloadSize, void* response, size_t responseSize,
	virtio_gpu_bo** bos = NULL, uint32 boCount = 0)
{
	size_t answerSize = response != NULL ? responseSize : sizeof(virtio_gpu_ctrl_hdr);
	size_t sentSize = (commandSize + payloadSize + 7) & ~(size_t)7;
	uint32 maxEntries = (sentSize + answerSize) / B_PAGE_SIZE + 4;
	virtio_gpu_request* request
		= (virtio_gpu_request*)malloc(sizeof(virtio_gpu_request) + sentSize + answerSize);
	physical_entry* entries
		= (physical_entry*)malloc((maxEntries + 2) * sizeof(physical_entry));
	status_t status = request != NULL && entries != NULL ? B_OK : B_NO_MEMORY;
	uint32 sent = maxEntries;
	uint32 answered = 2;
	if (status == B_OK) {
		memset(request, 0, sizeof(*request));
		request->waited = response != NULL;
		request->commandType = ((const virtio_gpu_ctrl_hdr*)command)->type;
		request->response = (virtio_gpu_ctrl_hdr*)(request->data + sentSize);
		request->bos = bos;
		request->boCount = boCount;
		memcpy(request->data, command, commandSize);
		if (payloadSize > 0)
			memcpy(request->data + commandSize, payload, payloadSize);
		memset(request->response, 0, answerSize);
		if ((((virtio_gpu_ctrl_hdr*)request->data)->flags & VIRTIO_GPU_FLAG_FENCE) != 0)
			((virtio_gpu_ctrl_hdr*)request->data)->fence_id = ++info->fenceId;
		status = get_memory_map_etc(B_SYSTEM_TEAM, request->data, commandSize + payloadSize,
			entries, &sent);
	}
	if (status == B_OK) {
		status = get_memory_map_etc(B_SYSTEM_TEAM, request->response, answerSize,
			entries + sent, &answered);
	}
	if (status == B_OK && sent + answered > info->virtio->queue_size(info->controlQueue))
		status = B_BUFFER_OVERFLOW;
	if (status == B_OK) {
		for (uint32 i = 0; i < boCount; i++) {
			bos[i]->users++;
			bos[i]->busy++;
		}
		bigtime_t end = system_time() + VIRTIO_GPU_TIMEOUT;
		while ((status = info->virtio->queue_request_v(info->controlQueue, entries, sent,
				answered, request)) == B_BUSY && system_time() < end)
			info->completed.Wait(&info->lock, B_RELATIVE_TIMEOUT, 10000);
		if (status != B_OK) {
			for (uint32 i = 0; i < boCount; i++) {
				bos[i]->users--;
				bos[i]->busy--;
			}
		}
	}
	free(entries);
	if (status != B_OK) {
		ERROR("could not queue a command: %s\n", strerror(status));
		free(request);
		free(bos);
		return status;
	}
	if (response == NULL)
		return B_OK;

	bigtime_t end = system_time() + VIRTIO_GPU_TIMEOUT;
	while (!request->done && system_time() < end)
		info->completed.Wait(&info->lock, B_RELATIVE_TIMEOUT, 100000);
	if (!request->done) {
		ERROR("the host does not answer command %#" B_PRIx32 "\n", request->commandType);
		request->waited = false;
		return B_TIMED_OUT;
	}
	memcpy(response, request->response, responseSize);
	request->next = info->dead;
	info->dead = request;
	return B_OK;
}


status_t
virtio_gpu_send_cmd(virtio_gpu_driver_info* info, void *cmd, size_t cmdSize, void *response,
    size_t responseSize, const void* payload = NULL, size_t payloadSize = 0)
{
	MutexLocker locker(info->lock);
	return virtio_gpu_queue(info, cmd, cmdSize, payload, payloadSize, response, responseSize);
}


status_t
virtio_gpu_get_display_info(virtio_gpu_driver_info* info)
{
	CALLED();
	struct virtio_gpu_ctrl_hdr hdr = {};
	struct virtio_gpu_resp_display_info displayInfo = {};

	hdr.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

	virtio_gpu_send_cmd(info, &hdr, sizeof(hdr), &displayInfo, sizeof(displayInfo));

	if (displayInfo.hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
		ERROR("failed getting display info\n");
		return B_ERROR;
	}

	if (!displayInfo.pmodes[0].enabled) {
		ERROR("pmodes[0] is not enabled\n");
		return B_BAD_VALUE;
	}

	info->displayWidth = displayInfo.pmodes[0].r.width;
	info->displayHeight = displayInfo.pmodes[0].r.height;
	TRACE("virtio_gpu_get_display_info width %" B_PRIu32 " height %" B_PRIu32 "\n",
		info->displayWidth, info->displayHeight);

	return B_OK;
}


status_t
virtio_gpu_get_edids(virtio_gpu_driver_info* info, int scanout)
{
	CALLED();
	struct virtio_gpu_cmd_get_edid getEdid = {};
	struct virtio_gpu_resp_edid response = {};
	getEdid.hdr.type = VIRTIO_GPU_CMD_GET_EDID;
	getEdid.scanout = scanout;

	virtio_gpu_send_cmd(info, &getEdid, sizeof(getEdid), &response, sizeof(response));

	if (response.hdr.type != VIRTIO_GPU_RESP_OK_EDID) {
		ERROR("failed getting edids %d\n", response.hdr.type);
		return B_ERROR;
	}

	info->sharedInfo->has_edid = true;
	memcpy(&info->sharedInfo->edid_raw, response.edid, sizeof(edid1_raw));
	TRACE("virtio_gpu_get_edids success\n");

	return B_OK;
}


status_t
virtio_gpu_create_2d(virtio_gpu_driver_info* info, int resourceId, int width, int height)
{
	CALLED();
	struct virtio_gpu_resource_create_2d resource = {};
	struct virtio_gpu_ctrl_hdr response = {};

	resource.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
	resource.resource_id = resourceId;
#if __HAIKU_BIG_ENDIAN
	resource.format = VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM;
#else
	resource.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
#endif
	resource.width = width;
	resource.height = height;

	virtio_gpu_send_cmd(info, &resource, sizeof(resource), &response, sizeof(response));

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("viogpu_create_2d: failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_unref(virtio_gpu_driver_info* info, int resourceId)
{
	CALLED();
	struct virtio_gpu_resource_unref resource = {};
	struct virtio_gpu_ctrl_hdr response = {};

	resource.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
	resource.resource_id = resourceId;

	virtio_gpu_send_cmd(info, &resource, sizeof(resource), &response, sizeof(response));

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_unref: failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_attach_backing(virtio_gpu_driver_info* info, uint32 resourceId,
	void* address, size_t size)
{
	uint32 count = size / B_PAGE_SIZE;
	physical_entry* map = (physical_entry*)malloc(count * sizeof(physical_entry));
	if (map == NULL)
		return B_NO_MEMORY;
	status_t status = get_memory_map_etc(B_SYSTEM_TEAM, address, size, map, &count);
	if (status != B_OK) {
		free(map);
		return status;
	}

	virtio_gpu_mem_entry* entries = (virtio_gpu_mem_entry*)calloc(count, sizeof(*entries));
	if (entries == NULL) {
		free(map);
		return B_NO_MEMORY;
	}
	for (uint32 i = 0; i < count; i++) {
		entries[i].addr = map[i].address;
		entries[i].length = map[i].size;
	}
	free(map);

	virtio_gpu_resource_attach_backing backing = {};
	backing.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
	backing.resource_id = resourceId;
	backing.nr_entries = count;
	virtio_gpu_ctrl_hdr response = {};
	status = virtio_gpu_send_cmd(info, &backing, sizeof(backing), &response,
		sizeof(response), entries, count * sizeof(*entries));
	free(entries);
	if (status != B_OK)
		return status;
	return response.type == VIRTIO_GPU_RESP_OK_NODATA ? B_OK : B_ERROR;
}


status_t
virtio_gpu_detach_backing(virtio_gpu_driver_info* info, int resourceId)
{
	CALLED();
	struct virtio_gpu_resource_detach_backing backing = {};
	struct virtio_gpu_ctrl_hdr response = {};

	backing.hdr.type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING;
	backing.resource_id = resourceId;

	virtio_gpu_send_cmd(info, &backing, sizeof(backing), &response, sizeof(response));

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_detach_backing failed: %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


static void
release_framebuffer(virtio_gpu_driver_info* info, uint32 resource, area_id area)
{
	if (virtio_gpu_unref(info, resource) == B_OK
		|| virtio_gpu_detach_backing(info, resource) == B_OK) {
		delete_area(area);
	} else {
		ERROR("could not release framebuffer backing for resource %" B_PRIu32 "\n", resource);
	}
}


status_t
virtio_gpu_set_scanout(virtio_gpu_driver_info* info, int scanoutId, int resourceId,
    uint32 width, uint32 height)
{
	CALLED();
	struct virtio_gpu_set_scanout set_scanout = {};
	struct virtio_gpu_ctrl_hdr response = {};

	set_scanout.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
	set_scanout.scanout_id = scanoutId;
	set_scanout.resource_id = resourceId;
	set_scanout.r.width = width;
	set_scanout.r.height = height;

	virtio_gpu_send_cmd(info, &set_scanout, sizeof(set_scanout), &response, sizeof(response));

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_set_scanout failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_transfer_to_host_2d(virtio_gpu_driver_info* info, int resourceId,
    uint32 width, uint32 height, uint32 top = 0)
{
	struct virtio_gpu_transfer_to_host_2d transferToHost = {};
	struct virtio_gpu_ctrl_hdr response = {};

	transferToHost.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
	transferToHost.resource_id = resourceId;
	transferToHost.r.width = width;
	transferToHost.r.height = height;
	transferToHost.r.y = top;
	transferToHost.offset = (uint64)top * width * 4;

	virtio_gpu_send_cmd(info, &transferToHost, sizeof(transferToHost), &response,
		sizeof(response));

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_transfer_to_host_2d failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_flush_resource(virtio_gpu_driver_info* info, int resourceId, uint32 width,
    uint32 height, uint32 top = 0)
{
	struct virtio_gpu_resource_flush resourceFlush = {};
	struct virtio_gpu_ctrl_hdr response = {};

	resourceFlush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
	resourceFlush.resource_id = resourceId;
	resourceFlush.r.width = width;
	resourceFlush.r.height = height;
	resourceFlush.r.y = top;

	virtio_gpu_send_cmd(info, &resourceFlush, sizeof(resourceFlush), &response, sizeof(response));

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_flush_resource failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}



// Copies a row of the frame buffer if it changed since the host was sent it.
static bool
virtio_gpu_row_changed(const uint64* row, uint64* sent, size_t bytes)
{
	size_t count = bytes / 8;
	size_t i = 0;
	for (; i + 8 <= count; i += 8) {
		if (((row[i] ^ sent[i]) | (row[i + 1] ^ sent[i + 1]) | (row[i + 2] ^ sent[i + 2])
				| (row[i + 3] ^ sent[i + 3]) | (row[i + 4] ^ sent[i + 4])
				| (row[i + 5] ^ sent[i + 5]) | (row[i + 6] ^ sent[i + 6])
				| (row[i + 7] ^ sent[i + 7])) != 0)
			break;
	}
	for (; i < count; i++) {
		if (row[i] != sent[i])
			break;
	}
	if (i == count && (bytes % 8 == 0
			|| *(const uint32*)(row + count) == *(const uint32*)(sent + count)))
		return false;
	memcpy(sent, row, bytes);
	return true;
}


status_t
virtio_update_thread(void *arg)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)arg;

	while (atomic_get(&info->updateThreadRunning) != 0) {
		bigtime_t start = system_time();
		MutexLocker commandLocker(&info->commandLock);
		uint32 width = info->displayWidth;
		uint32 height = info->displayHeight;
		const uint8* frameBuffer = info->sharedInfo->frame_buffer;
		uint32 top = height;
		uint32 bottom = 0;
		if (info->shadow != NULL) {
			for (uint32 y = 0; y < height; y++) {
				// A row of an odd width is not at a multiple of 8.
				if ((width & 1) != 0
					? memcmp(frameBuffer + y * width * 4, info->shadow + y * width * 4, width * 4) != 0
					: virtio_gpu_row_changed((const uint64*)(frameBuffer + y * width * 4),
						(uint64*)(info->shadow + y * width * 4), width * 4)) {
					if ((width & 1) != 0)
						memcpy(info->shadow + y * width * 4, frameBuffer + y * width * 4, width * 4);
					if (top == height)
						top = y;
					bottom = y + 1;
				}
			}
		} else {
			top = 0;
			bottom = height;
		}
		if (top < bottom) {
			virtio_gpu_transfer_to_host_2d(info, info->displayResourceId, width, bottom - top,
				top);
			virtio_gpu_flush_resource(info, info->displayResourceId, width, bottom - top, top);
		}
		commandLocker.Unlock();
		bigtime_t delay = system_time() - start;
		if (delay < 16666)
			snooze(16666 - delay);
	}
	return B_OK;
}


status_t
virtio_gpu_set_display_mode(virtio_gpu_driver_info* info, display_mode *mode)
{
	CALLED();

	uint32 width = mode->virtual_width;
	uint32 height = mode->virtual_height;
	uint64 bytes = (uint64)width * height * 4;
	if (width == 0 || height == 0 || bytes > 128 * 1024 * 1024
		|| mode->space != B_RGB32)
		return B_BAD_VALUE;

	size_t size = ROUND_TO_PAGE_SIZE((size_t)bytes);
	void* framebuffer;
	area_id area = create_area("virtio_gpu framebuffer", &framebuffer, B_ANY_KERNEL_ADDRESS,
		size, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (area < 0)
		return area;

	uint32 resource = info->nextResourceId = info->nextResourceId % (VIRTIO_GPU_FIRST_BO - 1) + 1;
	status_t status = virtio_gpu_create_2d(info, resource, width, height);
	if (status != B_OK) {
		delete_area(area);
		return status;
	}
	status = virtio_gpu_attach_backing(info, resource, framebuffer, size);
	if (status == B_OK)
		status = virtio_gpu_transfer_to_host_2d(info, resource, width, height);
	if (status == B_OK)
		status = virtio_gpu_set_scanout(info, 0, resource, width, height);
	if (status != B_OK) {
		release_framebuffer(info, resource, area);
		return status;
	}

	// SET_SCANOUT succeeded. The new resource is now live and the old
	// backing can be released once the host acknowledges RESOURCE_UNREF.
	uint32 oldResource = info->displayResourceId;
	area_id oldArea = info->framebufferArea;
	info->displayResourceId = resource;
	info->framebufferArea = area;
	info->displayWidth = width;
	info->displayHeight = height;
	virtio_gpu_shared_info& shared = *info->sharedInfo;
	shared.frame_buffer_area = area;
	shared.frame_buffer = (uint8*)framebuffer;
	shared.bytes_per_row = width * 4;
	shared.current_mode = *mode;
	if (oldArea >= 0)
		release_framebuffer(info, oldResource, oldArea);
	virtio_gpu_flush_resource(info, resource, width, height);

	if (info->shadowArea >= 0)
		delete_area(info->shadowArea);
	info->shadow = NULL;
	info->shadowArea = create_area("virtio_gpu sent", (void**)&info->shadow,
		B_ANY_KERNEL_ADDRESS, size, B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (info->shadowArea < 0)
		info->shadow = NULL;
	else
		memset(info->shadow, 0xa5, size);

	return B_OK;
}


//	#pragma mark - 3D


// lock is held, as by all of these.
static virtio_gpu_bo*
virtio_gpu_3d_lookup(virtio_gpu_handle* file, uint32 id)
{
	if (id < VIRTIO_GPU_FIRST_BO || id >= VIRTIO_GPU_BO_COUNT)
		return NULL;
	virtio_gpu_bo* bo = file->info->bos[id];
	return bo != NULL && bo->file == file ? bo : NULL;
}


static status_t
virtio_gpu_3d_context(virtio_gpu_handle* file)
{
	virtio_gpu_driver_info* info = file->info;
	if ((info->features & VIRTIO_GPU_F_VIRGL) == 0)
		return B_NOT_SUPPORTED;
	if (file->context != 0)
		return B_OK;
	file->context = ++info->nextContext;
	virtio_gpu_ctx_create create = {};
	create.hdr.type = VIRTIO_GPU_CMD_CTX_CREATE;
	create.hdr.ctx_id = file->context;
	status_t status = virtio_gpu_queue(info, &create, sizeof(create), NULL, 0, NULL, 0);
	if (status != B_OK)
		file->context = 0;
	return status;
}


static virtio_gpu_bo**
virtio_gpu_bo_list(virtio_gpu_bo* bo)
{
	virtio_gpu_bo** list = (virtio_gpu_bo**)malloc(sizeof(virtio_gpu_bo*));
	if (list != NULL)
		*list = bo;
	return list;
}


// The host is done with it once it has answered the last of these, and all
// the requests before that use it: then its memory goes.
static void
virtio_gpu_3d_close(virtio_gpu_handle* file, virtio_gpu_bo* bo)
{
	virtio_gpu_driver_info* info = file->info;
	bo->file = NULL;
	virtio_gpu_ctx_resource detach = {};
	detach.hdr.type = VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE;
	detach.hdr.ctx_id = file->context;
	detach.resource_id = bo->id;
	virtio_gpu_queue(info, &detach, sizeof(detach), NULL, 0, NULL, 0);
	virtio_gpu_resource_unref unref = {};
	unref.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
	unref.resource_id = bo->id;
	virtio_gpu_bo** list = virtio_gpu_bo_list(bo);
	if (list == NULL || virtio_gpu_queue(info, &unref, sizeof(unref), NULL, 0, NULL, 0, list, 1)
			!= B_OK) {
		// The host may still use its memory: it is kept for good.
		return;
	}
	bo->users--;
		// the file's; the request just queued has one
}


static void
virtio_gpu_3d_free(virtio_gpu_handle* file)
{
	virtio_gpu_driver_info* info = file->info;
	if (file->context == 0)
		return;
	MutexLocker locker(info->lock);
	for (uint32 i = VIRTIO_GPU_FIRST_BO; i < VIRTIO_GPU_BO_COUNT; i++) {
		if (info->bos[i] != NULL && info->bos[i]->file == file)
			virtio_gpu_3d_close(file, info->bos[i]);
	}
	virtio_gpu_ctx_destroy destroy = {};
	destroy.hdr.type = VIRTIO_GPU_CMD_CTX_DESTROY;
	destroy.hdr.ctx_id = file->context;
	virtio_gpu_queue(info, &destroy, sizeof(destroy), NULL, 0, NULL, 0);
}


static status_t
virtio_gpu_3d_get_caps(virtio_gpu_handle* file, virtio_gpu_3d_caps& request)
{
	virtio_gpu_driver_info* info = file->info;
	if ((info->features & VIRTIO_GPU_F_VIRGL) == 0)
		return B_NOT_SUPPORTED;
	for (uint32 i = 0; i < 8; i++) {
		virtio_gpu_get_capset_info get = {};
		virtio_gpu_resp_capset_info found = {};
		get.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET_INFO;
		get.capset_index = i;
		status_t status = virtio_gpu_send_cmd(info, &get, sizeof(get), &found, sizeof(found));
		if (status != B_OK)
			return status;
		if (found.hdr.type != VIRTIO_GPU_RESP_OK_CAPSET_INFO || found.capset_id == 0)
			break;
		if (found.capset_id != request.id)
			continue;
		if (found.capset_max_size > 64 * 1024 || request.version > found.capset_max_version)
			return B_NOT_SUPPORTED;
		size_t size = sizeof(virtio_gpu_resp_capset) + found.capset_max_size;
		virtio_gpu_resp_capset* caps = (virtio_gpu_resp_capset*)malloc(size);
		if (caps == NULL)
			return B_NO_MEMORY;
		virtio_gpu_get_capset getCaps = {};
		getCaps.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET;
		getCaps.capset_id = request.id;
		getCaps.capset_version = request.version;
		status = virtio_gpu_send_cmd(info, &getCaps, sizeof(getCaps), caps, size);
		if (status == B_OK && caps->hdr.type != VIRTIO_GPU_RESP_OK_CAPSET)
			status = B_ERROR;
		if (status == B_OK) {
			size_t room = min_c(request.size, found.capset_max_size);
			if (!IS_USER_ADDRESS(request.address))
				status = B_BAD_ADDRESS;
			else
				status = user_memcpy((void*)(addr_t)request.address, caps->capset_data, room);
			request.size = found.capset_max_size;
		}
		free(caps);
		return status;
	}
	return B_NOT_SUPPORTED;
}


static status_t
virtio_gpu_3d_create_bo(virtio_gpu_handle* file, struct virtio_gpu_3d_create& request)
{
	virtio_gpu_driver_info* info = file->info;
	if (request.size > VIRTIO_GPU_MAX_BO_SIZE)
		return B_BAD_VALUE;
	size_t size = ROUND_TO_PAGE_SIZE((size_t)(request.size == 0 ? 1 : request.size));

	virtio_gpu_bo* bo = (virtio_gpu_bo*)calloc(1, sizeof(virtio_gpu_bo));
	if (bo == NULL)
		return B_NO_MEMORY;
	void* address;
	bo->size = size;
	bo->users = 1;
	bo->file = file;
	bo->area = create_area("virtio_gpu buffer", &address, B_ANY_KERNEL_ADDRESS, size,
		B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	status_t status = bo->area < 0 ? bo->area : B_OK;
	uint32 count = size / B_PAGE_SIZE;
	physical_entry* map = (physical_entry*)malloc(count * sizeof(physical_entry));
	virtio_gpu_mem_entry* entries
		= (virtio_gpu_mem_entry*)calloc(count, sizeof(virtio_gpu_mem_entry));
	if (status == B_OK && (map == NULL || entries == NULL))
		status = B_NO_MEMORY;
	if (status == B_OK)
		status = get_memory_map_etc(B_SYSTEM_TEAM, address, size, map, &count);
	if (status == B_OK) {
		for (uint32 i = 0; i < count; i++) {
			entries[i].addr = map[i].address;
			entries[i].length = map[i].size;
		}
	}
	free(map);

	MutexLocker locker(info->lock);
	if (status == B_OK)
		status = virtio_gpu_3d_context(file);
	if (status == B_OK) {
		status = B_NO_MEMORY;
		for (uint32 i = VIRTIO_GPU_FIRST_BO; i < VIRTIO_GPU_BO_COUNT; i++) {
			uint32 id = info->nextBo++;
			if (info->nextBo == VIRTIO_GPU_BO_COUNT)
				info->nextBo = VIRTIO_GPU_FIRST_BO;
			if (info->bos[id] == NULL) {
				bo->id = id;
				info->bos[id] = bo;
				status = B_OK;
				break;
			}
		}
	}
	if (status != B_OK) {
		locker.Unlock();
		free(entries);
		if (bo->area >= 0)
			delete_area(bo->area);
		free(bo);
		return status;
	}

	virtio_gpu_resource_create_3d create = {};
	create.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D;
	create.hdr.ctx_id = file->context;
	create.resource_id = bo->id;
	create.target = request.target;
	create.format = request.format;
	create.bind = request.bind;
	create.width = request.width;
	create.height = request.height;
	create.depth = request.depth;
	create.array_size = request.array_size;
	create.last_level = request.last_level;
	create.nr_samples = request.nr_samples;
	create.flags = request.flags;
	status = virtio_gpu_queue(info, &create, sizeof(create), NULL, 0, NULL, 0);
	if (status == B_OK) {
		virtio_gpu_resource_attach_backing backing = {};
		backing.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
		backing.hdr.ctx_id = file->context;
		backing.resource_id = bo->id;
		backing.nr_entries = count;
		status = virtio_gpu_queue(info, &backing, sizeof(backing), entries,
			count * sizeof(virtio_gpu_mem_entry), NULL, 0);
	}
	if (status == B_OK) {
		virtio_gpu_ctx_resource attach = {};
		attach.hdr.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE;
		attach.hdr.ctx_id = file->context;
		attach.resource_id = bo->id;
		status = virtio_gpu_queue(info, &attach, sizeof(attach), NULL, 0, NULL, 0);
	}
	free(entries);
	if (status != B_OK)
		virtio_gpu_3d_close(file, bo);
	request.handle = bo->id;
	return status;
}


static status_t
virtio_gpu_3d_transfer_bo(virtio_gpu_handle* file, const struct virtio_gpu_3d_transfer& request,
	bool toHost)
{
	virtio_gpu_driver_info* info = file->info;
	MutexLocker locker(info->lock);
	virtio_gpu_bo* bo = virtio_gpu_3d_lookup(file, request.handle);
	if (bo == NULL)
		return B_BAD_VALUE;
	virtio_gpu_transfer_host_3d transfer = {};
	transfer.hdr.type = toHost
		? VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D : VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D;
	transfer.hdr.ctx_id = file->context;
	transfer.box.x = request.x;
	transfer.box.y = request.y;
	transfer.box.z = request.z;
	transfer.box.w = request.w;
	transfer.box.h = request.h;
	transfer.box.d = request.d;
	transfer.offset = request.offset;
	transfer.resource_id = request.handle;
	transfer.level = request.level;
	transfer.stride = request.stride;
	transfer.layer_stride = request.layer_stride;
	virtio_gpu_bo** list = virtio_gpu_bo_list(bo);
	if (list == NULL)
		return B_NO_MEMORY;
	return virtio_gpu_queue(info, &transfer, sizeof(transfer), NULL, 0, NULL, 0, list, 1);
}


static status_t
virtio_gpu_3d_wait(virtio_gpu_handle* file, const struct virtio_gpu_3d_handle& request)
{
	virtio_gpu_driver_info* info = file->info;
	MutexLocker locker(info->lock);
	bigtime_t end = system_time() + VIRTIO_GPU_TIMEOUT;
	while (true) {
		// Looked up each time: it can be closed meanwhile.
		virtio_gpu_bo* bo = virtio_gpu_3d_lookup(file, request.handle);
		if (bo == NULL)
			return B_BAD_VALUE;
		if (bo->busy == 0)
			return B_OK;
		if ((request.flags & VIRTIO_GPU_3D_NO_WAIT) != 0)
			return B_BUSY;
		if (system_time() > end)
			return B_TIMED_OUT;
		status_t status = info->completed.Wait(&info->lock,
			B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT, 100000);
		if (status == B_INTERRUPTED)
			return status;
	}
}


static status_t
virtio_gpu_3d_submit_commands(virtio_gpu_handle* file, const struct virtio_gpu_3d_submit& request)
{
	virtio_gpu_driver_info* info = file->info;
	if (request.size == 0 || request.size > VIRTIO_GPU_MAX_SUBMIT || request.size % 4 != 0
		|| request.handle_count > VIRTIO_GPU_BO_COUNT)
		return B_BAD_VALUE;
	if (!IS_USER_ADDRESS(request.commands)
		|| (request.handle_count > 0 && !IS_USER_ADDRESS(request.handles)))
		return B_BAD_ADDRESS;

	void* commands = malloc(request.size);
	uint32* handles = (uint32*)malloc(max_c(request.handle_count, 1) * sizeof(uint32));
	virtio_gpu_bo** list
		= (virtio_gpu_bo**)malloc(max_c(request.handle_count, 1) * sizeof(virtio_gpu_bo*));
	status_t status = B_OK;
	if (commands == NULL || handles == NULL || list == NULL)
		status = B_NO_MEMORY;
	else if (user_memcpy(commands, (void*)(addr_t)request.commands, request.size) != B_OK
		|| (request.handle_count > 0 && user_memcpy(handles, (void*)(addr_t)request.handles,
			request.handle_count * sizeof(uint32)) != B_OK))
		status = B_BAD_ADDRESS;

	if (status == B_OK) {
		MutexLocker locker(info->lock);
		status = virtio_gpu_3d_context(file);
		for (uint32 i = 0; status == B_OK && i < request.handle_count; i++) {
			list[i] = virtio_gpu_3d_lookup(file, handles[i]);
			if (list[i] == NULL)
				status = B_BAD_VALUE;
		}
		if (status == B_OK) {
			virtio_gpu_cmd_submit submit = {};
			submit.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
			submit.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
			submit.hdr.ctx_id = file->context;
			submit.size = request.size;
			status = virtio_gpu_queue(info, &submit, sizeof(submit), commands, request.size,
				NULL, 0, list, request.handle_count);
			list = NULL;
				// the queue's
		}
	}
	free(commands);
	free(handles);
	free(list);
	return status;
}


static status_t
virtio_gpu_3d_map(virtio_gpu_handle* file, struct virtio_gpu_3d_handle& request)
{
	virtio_gpu_driver_info* info = file->info;
	MutexLocker locker(info->lock);
	virtio_gpu_bo* bo = virtio_gpu_3d_lookup(file, request.handle);
	if (bo == NULL)
		return B_BAD_VALUE;
	area_id source = bo->area;
	locker.Unlock();

	void* address = NULL;
	area_id area = vm_clone_area(team_get_current_team_id(), "virtio_gpu mapping", &address,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, 0, source, true);
	if (area < 0)
		return area;
	request.address = (addr_t)address;
	return B_OK;
}


template<typename Type>
static status_t
virtio_gpu_copy_in(Type& request, void* buffer, size_t length)
{
	if (length != sizeof(Type))
		return B_BAD_VALUE;
	if (!IS_USER_ADDRESS(buffer))
		return B_BAD_ADDRESS;
	return user_memcpy(&request, buffer, sizeof(Type));
}


static status_t
virtio_gpu_3d_ioctl(virtio_gpu_handle* file, uint32 op, void* buffer, size_t length)
{
	virtio_gpu_driver_info* info = file->info;
	status_t status;
	switch (op) {
		case VIRTIO_GPU_3D_GET_CAPS:
		{
			struct virtio_gpu_3d_caps request;
			status = virtio_gpu_copy_in(request, buffer, length);
			if (status == B_OK)
				status = virtio_gpu_3d_get_caps(file, request);
			if (status == B_OK)
				status = user_memcpy(buffer, &request, sizeof(request));
			return status;
		}
		case VIRTIO_GPU_3D_CREATE:
		{
			struct virtio_gpu_3d_create request;
			status = virtio_gpu_copy_in(request, buffer, length);
			if (status == B_OK)
				status = virtio_gpu_3d_create_bo(file, request);
			if (status == B_OK)
				status = user_memcpy(buffer, &request, sizeof(request));
			return status;
		}
		case VIRTIO_GPU_3D_CLOSE:
		{
			struct virtio_gpu_3d_handle request;
			status = virtio_gpu_copy_in(request, buffer, length);
			if (status != B_OK)
				return status;
			MutexLocker locker(info->lock);
			virtio_gpu_bo* bo = virtio_gpu_3d_lookup(file, request.handle);
			if (bo == NULL)
				return B_BAD_VALUE;
			virtio_gpu_3d_close(file, bo);
			return B_OK;
		}
		case VIRTIO_GPU_3D_MAP:
		{
			struct virtio_gpu_3d_handle request;
			status = virtio_gpu_copy_in(request, buffer, length);
			if (status == B_OK)
				status = virtio_gpu_3d_map(file, request);
			if (status == B_OK)
				status = user_memcpy(buffer, &request, sizeof(request));
			return status;
		}
		case VIRTIO_GPU_3D_TO_HOST:
		case VIRTIO_GPU_3D_FROM_HOST:
		{
			struct virtio_gpu_3d_transfer request;
			status = virtio_gpu_copy_in(request, buffer, length);
			if (status == B_OK) {
				status = virtio_gpu_3d_transfer_bo(file, request,
					op == VIRTIO_GPU_3D_TO_HOST);
			}
			return status;
		}
		case VIRTIO_GPU_3D_WAIT:
		{
			struct virtio_gpu_3d_handle request;
			status = virtio_gpu_copy_in(request, buffer, length);
			return status == B_OK ? virtio_gpu_3d_wait(file, request) : status;
		}
		case VIRTIO_GPU_3D_SUBMIT:
		{
			struct virtio_gpu_3d_submit request;
			status = virtio_gpu_copy_in(request, buffer, length);
			return status == B_OK ? virtio_gpu_3d_submit_commands(file, request) : status;
		}
	}
	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - device module API


static status_t
virtio_gpu_init_device(void* _info, void** _cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_info;

	device_node* parent = sDeviceManager->get_parent_node(info->node);
	sDeviceManager->get_driver(parent, (driver_module_info**)&info->virtio,
		(void**)&info->virtio_device);
	sDeviceManager->put_node(parent);

	info->virtio->negotiate_features(info->virtio_device, VIRTIO_GPU_F_EDID | VIRTIO_GPU_F_VIRGL,
		 &info->features, &get_feature_name);

	// TODO read config

	// Setup queues
	::virtio_queue virtioQueues[2];
	status_t status = info->virtio->alloc_queues(info->virtio_device, 2,
		virtioQueues, NULL);
	if (status != B_OK) {
		ERROR("queue allocation failed (%s)\n", strerror(status));
		return status;
	}

	info->controlQueue = virtioQueues[0];
	info->cursorQueue = virtioQueues[1];

	info->interruptSem = create_sem(0, "virtio_gpu answers");
	if (info->interruptSem < B_OK)
		return info->interruptSem;
	mutex_init(&info->commandLock, "virtiogpu command lock");
	mutex_init(&info->openLock, "virtiogpu open lock");
	mutex_init(&info->lock, "virtiogpu queue lock");
	info->completed.Init(info, "virtio_gpu completed");
	info->nextBo = VIRTIO_GPU_FIRST_BO;
	info->bos = (virtio_gpu_bo**)calloc(VIRTIO_GPU_BO_COUNT, sizeof(virtio_gpu_bo*));
	if (info->bos == NULL) {
		status = B_NO_MEMORY;
		goto err3;
	}

	// Setup interrupt
	status = info->virtio->setup_interrupt(info->virtio_device, NULL, info);
	if (status != B_OK) {
		ERROR("interrupt setup failed (%s)\n", strerror(status));
		goto err3;
	}

	status = info->virtio->queue_setup_interrupt(info->controlQueue,
		virtio_gpu_vqwait, info);
	if (status != B_OK) {
		ERROR("queue interrupt setup failed (%s)\n", strerror(status));
		goto err3;
	}

	info->reaperRunning = 1;
	info->reaper = spawn_kernel_thread(virtio_gpu_reaper, "virtio_gpu answers",
		B_REAL_TIME_DISPLAY_PRIORITY, info);
	if (info->reaper < B_OK) {
		status = info->reaper;
		goto err3;
	}
	resume_thread(info->reaper);

	*_cookie = info;
	return B_OK;

err3:
	free(info->bos);
	mutex_destroy(&info->lock);
	mutex_destroy(&info->openLock);
	mutex_destroy(&info->commandLock);
	delete_sem(info->interruptSem);
	return status;
}


static void
virtio_gpu_uninit_device(void* _cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_cookie;

	info->virtio->free_interrupts(info->virtio_device);
	atomic_set(&info->reaperRunning, 0);
	status_t result;
	wait_for_thread(info->reaper, &result);
	delete_sem(info->interruptSem);

	mutex_destroy(&info->lock);
	mutex_destroy(&info->openLock);
	mutex_destroy(&info->commandLock);
	free(info->bos);
	info->virtio->free_queues(info->virtio_device);
}


static status_t
virtio_gpu_open(void* _info, const char* path, int openMode, void** _cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_info;
	status_t status;
	size_t sharedSize = (sizeof(virtio_gpu_shared_info) + 7) & ~7;
	MutexLocker commandLocker;

	virtio_gpu_handle* handle = (virtio_gpu_handle*)malloc(
		sizeof(virtio_gpu_handle));
	if (handle == NULL)
		return B_NO_MEMORY;

	MutexLocker openLocker(&info->openLock);
	handle->info = info;
	handle->context = 0;
	if (info->openCount > 0) {
		info->openCount++;
		*_cookie = handle;
		return B_OK;
	}
	display_mode mode = {};
	info->shadowArea = -1;
	info->sharedArea = -1;
	info->framebufferArea = -1;

	info->sharedArea = create_area("virtio_gpu shared info",
		(void**)&info->sharedInfo, B_ANY_KERNEL_ADDRESS,
		ROUND_TO_PAGE_SIZE(sharedSize), B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
	if (info->sharedArea < 0) {
		status = info->sharedArea;
		goto error;
	}
	memset(info->sharedInfo, 0, sizeof(virtio_gpu_shared_info));

	commandLocker.SetTo(&info->commandLock, false, true);

	status = virtio_gpu_get_display_info(info);
	if (status != B_OK)
		goto error;

	if ((info->features & VIRTIO_GPU_F_EDID) != 0)
		virtio_gpu_get_edids(info, 0);

	if (info->displayWidth > UINT16_MAX || info->displayHeight > UINT16_MAX) {
		status = B_BAD_VALUE;
		goto error;
	}
	mode.virtual_width = info->displayWidth;
	mode.virtual_height = info->displayHeight;
	mode.space = B_RGB32;
	status = virtio_gpu_set_display_mode(info, &mode);
	if (status != B_OK)
		goto error;

	atomic_set(&info->updateThreadRunning, 1);
	info->updateThread = spawn_kernel_thread(virtio_update_thread, "virtio_gpu update",
		B_DISPLAY_PRIORITY, info);
	if (info->updateThread < B_OK) {
		status = info->updateThread;
		goto error;
	}
	resume_thread(info->updateThread);

	info->openCount = 1;

	*_cookie = handle;
	return B_OK;

error:
	if (info->framebufferArea >= 0)
		release_framebuffer(info, info->displayResourceId, info->framebufferArea);
	info->framebufferArea = -1;
	delete_area(info->sharedArea);
	info->sharedArea = -1;
	free(handle);
	return status;
}


static status_t
virtio_gpu_close(void* cookie)
{
	return B_OK;
}


static status_t
virtio_gpu_free(void* cookie)
{
	CALLED();
	virtio_gpu_handle* handle = (virtio_gpu_handle*)cookie;

	virtio_gpu_driver_info* info = handle->info;
	virtio_gpu_3d_free(handle);
	MutexLocker openLocker(&info->openLock);
	if (--info->openCount != 0) {
		free(handle);
		return B_OK;
	}

	atomic_set(&info->updateThreadRunning, 0);
	status_t result;
	wait_for_thread(info->updateThread, &result);
	info->updateThread = -1;
	MutexLocker commandLocker(&info->commandLock);
	virtio_gpu_set_scanout(info, 0, 0, 0, 0);
	release_framebuffer(info, info->displayResourceId, info->framebufferArea);
	info->framebufferArea = -1;
	if (info->shadowArea >= 0)
		delete_area(info->shadowArea);
	info->shadowArea = -1;
	info->shadow = NULL;
	delete_area(info->sharedArea);
	info->sharedArea = -1;
	free(handle);
	return B_OK;
}


static void
virtio_gpu_vqwait(void* driverCookie, void* cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)cookie;

	release_sem_etc(info->interruptSem, 1, B_DO_NOT_RESCHEDULE);
}


static status_t
virtio_gpu_read(void* cookie, off_t pos, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
virtio_gpu_write(void* cookie, off_t pos, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
virtio_gpu_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	CALLED();
	virtio_gpu_handle* handle = (virtio_gpu_handle*)cookie;
	virtio_gpu_driver_info* info = handle->info;

	// TRACE("ioctl(op = %lx)\n", op);

	if (op >= VIRTIO_GPU_3D_GET_CAPS && op <= VIRTIO_GPU_3D_SUBMIT)
		return virtio_gpu_3d_ioctl(handle, op, buffer, length);

	switch (op) {
		case B_GET_ACCELERANT_SIGNATURE:
			dprintf(DEVICE_NAME ": acc: %s\n", ACCELERANT_NAME);
			if (user_strlcpy((char*)buffer, ACCELERANT_NAME,
					B_FILE_NAME_LENGTH) < B_OK)
				return B_BAD_ADDRESS;

			return B_OK;

		// needed to share data between kernel and accelerant
		case VIRTIO_GPU_GET_PRIVATE_DATA:
			return user_memcpy(buffer, &info->sharedArea, sizeof(area_id));

		case VIRTIO_GPU_SET_DISPLAY_MODE:
		{
			if (length != sizeof(display_mode))
				return B_BAD_VALUE;

			display_mode mode;
			if (user_memcpy(&mode, buffer, sizeof(display_mode)) != B_OK)
				return B_BAD_ADDRESS;

			MutexLocker commandLocker(&info->commandLock);

			return virtio_gpu_set_display_mode(info, &mode);
		}
		default:
			ERROR("ioctl: unknown message %" B_PRIx32 "\n", op);
			break;
	}


	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module API


static float
virtio_gpu_supports_device(device_node* parent)
{
	CALLED();
	const char* bus;
	uint16 deviceType;

	// make sure parent is really the Virtio bus manager
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false))
		return -1;

	if (strcmp(bus, "virtio"))
		return 0.0;

	// check whether it's really a Virtio GPU device
	if (sDeviceManager->get_attr_uint16(parent, VIRTIO_DEVICE_TYPE_ITEM,
			&deviceType, true) != B_OK || deviceType != VIRTIO_DEVICE_ID_GPU)
		return 0.0;

	TRACE("Virtio gpu device found!\n");

	// before the system's own, which is 0.6
	return 0.8;
}


static status_t
virtio_gpu_register_device(device_node* node)
{
	CALLED();

	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "Virtio GPU"} },
		{ NULL }
	};

	return sDeviceManager->register_node(node, VIRTIO_GPU_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
virtio_gpu_init_driver(device_node* node, void** cookie)
{
	CALLED();

	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)malloc(
		sizeof(virtio_gpu_driver_info));
	if (info == NULL)
		return B_NO_MEMORY;

	memset(info, 0, sizeof(*info));

	info->framebufferArea = -1;
	info->shadowArea = -1;
	info->sharedArea = -1;

	info->node = node;

	*cookie = info;
	return B_OK;
}


static void
virtio_gpu_uninit_driver(void* _cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_cookie;
	free(info);
}


static status_t
virtio_gpu_register_child_devices(void* _cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_cookie;
	status_t status;

	int32 id = sDeviceManager->create_id(VIRTIO_GPU_DEVICE_ID_GENERATOR);
	if (id < 0)
		return id;

	char name[64];
	snprintf(name, sizeof(name), "graphics/virtio/%" B_PRId32,
		id);

	status = sDeviceManager->publish_device(info->node, name,
		VIRTIO_GPU_DEVICE_MODULE_NAME);
	if (status != B_OK)
		sDeviceManager->free_id(VIRTIO_GPU_DEVICE_ID_GENERATOR, id);
	return status;
}


//	#pragma mark -


module_dependency module_dependencies[] = {
	{B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager},
	{}
};

struct device_module_info sVirtioGpuDevice = {
	{
		VIRTIO_GPU_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	virtio_gpu_init_device,
	virtio_gpu_uninit_device,
	NULL, // remove,

	virtio_gpu_open,
	virtio_gpu_close,
	virtio_gpu_free,
	virtio_gpu_read,
	virtio_gpu_write,
	NULL,	// io
	virtio_gpu_ioctl,

	NULL,	// select
	NULL,	// deselect
};

struct driver_module_info sVirtioGpuDriver = {
	{
		VIRTIO_GPU_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	virtio_gpu_supports_device,
	virtio_gpu_register_device,
	virtio_gpu_init_driver,
	virtio_gpu_uninit_driver,
	virtio_gpu_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};

module_info* modules[] = {
	(module_info*)&sVirtioGpuDriver,
	(module_info*)&sVirtioGpuDevice,
	NULL
};
