// SPDX-License-Identifier: GPL-2.0-or-later
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#include <android/hardware_buffer.h>
#endif
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "gpu_share.h"

#define VK_FUNCS \
	I(EnumeratePhysicalDevices) I(GetPhysicalDeviceMemoryProperties) I(GetPhysicalDeviceQueueFamilyProperties) \
	I(EnumerateDeviceExtensionProperties) I(CreateDevice) I(DestroyInstance) I(GetDeviceProcAddr) \
	D(DestroyDevice) D(GetDeviceQueue) D(CreateBuffer) D(DestroyBuffer) D(GetBufferMemoryRequirements) \
	D(AllocateMemory) D(FreeMemory) D(BindBufferMemory) D(MapMemory) D(GetMemoryFdKHR) \
	D(CreateImage) D(DestroyImage) D(BindImageMemory) D(GetImageMemoryRequirements) \
	D(CreateCommandPool) D(DestroyCommandPool) D(AllocateCommandBuffers) D(BeginCommandBuffer) D(EndCommandBuffer) \
	D(CmdPipelineBarrier) D(CmdCopyBufferToImage) D(CmdCopyImageToBuffer) D(QueueSubmit) \
	D(CreateFence) D(DestroyFence) D(WaitForFences) D(ResetFences) D(DeviceWaitIdle)
#ifdef __ANDROID__
#define VK_FUNCS_ANDROID D(GetAndroidHardwareBufferPropertiesANDROID)
#else
#define VK_FUNCS_ANDROID
#endif
#define I(n) static PFN_vk##n vk##n;
#define D(n) static PFN_vk##n vk##n;
VK_FUNCS VK_FUNCS_ANDROID
#undef I
#undef D

struct image {
	VkImage image;
	VkDeviceMemory memory;
	void *native;
#ifndef __ANDROID__
	struct share_buf out;	/* tests read the image back into this */
#endif
};

static struct {
	void (*log)(const char *msg);
	void *lib;
	VkInstance inst;
	VkPhysicalDevice phys;
	VkDevice dev;
	VkQueue queue;
	uint32_t family;
	VkPhysicalDeviceMemoryProperties mem;
	VkCommandPool pool;
	VkCommandBuffer cmd;
	VkFence fence;
	struct image img[SHARE_IMAGES];
	uint32_t w, h;
	int next;
	bool native;		/* sharing by file descriptor does not work here */
} V;

static bool fail(const char *f, ...)
{
	char m[200] = "screen: not kept on the GPU: ";
	size_t n = strlen(m);
	va_list a;

	va_start(a, f);
	vsnprintf(m + n, sizeof(m) - n, f, a);
	va_end(a);
	V.log(m);
	return false;
}

static bool open_device(void)
{
	static const char *const want[] = {
		VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
#ifdef __ANDROID__
		VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
		VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
#endif
	};
	const uint32_t n_want = sizeof(want) / sizeof(*want);
	static VkExtensionProperties have[512];
	VkQueueFamilyProperties q[16];
	uint32_t n = 1, nq = 16;
	VkResult r;
	PFN_vkGetInstanceProcAddr gipa;
	PFN_vkCreateInstance create;
	const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
	const VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
	const float prio = 1;
	VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio };
	VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
		.enabledExtensionCount = n_want, .ppEnabledExtensionNames = want };

	V.lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
	if (!V.lib)
		V.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
	gipa = V.lib ? (PFN_vkGetInstanceProcAddr)dlsym(V.lib, "vkGetInstanceProcAddr") : NULL;
	create = gipa ? (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance") : NULL;
	if (!create)
		return fail("no Vulkan");
	if ((r = create(&ici, NULL, &V.inst)))
		return fail("vkCreateInstance %d", r);
#define I(f) if (!(vk##f = (PFN_vk##f)gipa(V.inst, "vk" #f))) return fail("no vk" #f);
#define D(f)
	VK_FUNCS
#undef I
#undef D
	/* The first one, as Mesa takes */
	r = vkEnumeratePhysicalDevices(V.inst, &n, &V.phys);
	if (r < 0 || !n)
		return fail("no device (%d)", r);
	n = 512;
	vkEnumerateDeviceExtensionProperties(V.phys, NULL, &n, have);
	for (uint32_t i = 0; i < n_want; i++) {
		uint32_t k = 0;

		while (k < n && strcmp(have[k].extensionName, want[i]))
			k++;
		if (k == n)
			return fail("no %s", want[i]);
	}
	vkGetPhysicalDeviceQueueFamilyProperties(V.phys, &nq, q);
	for (qci.queueFamilyIndex = 0; qci.queueFamilyIndex < nq; qci.queueFamilyIndex++)
		if (q[qci.queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT)
			break;
	if (qci.queueFamilyIndex == nq)
		return fail("no queue");
	V.family = qci.queueFamilyIndex;
	if ((r = vkCreateDevice(V.phys, &dci, NULL, &V.dev)))
		return fail("vkCreateDevice %d", r);
#define I(f)
#define D(f) if (!(vk##f = (PFN_vk##f)vkGetDeviceProcAddr(V.dev, "vk" #f))) return fail("no vk" #f);
	VK_FUNCS VK_FUNCS_ANDROID
#undef I
#undef D
	vkGetDeviceQueue(V.dev, V.family, 0, &V.queue);
	vkGetPhysicalDeviceMemoryProperties(V.phys, &V.mem);
	return true;
}

bool share_start(void (*log)(const char *msg))
{
	VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
	VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandBufferCount = 1 };
	const VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };

	memset(&V, 0, sizeof(V));
	V.log = log;
	if (!open_device()) {
		share_stop();
		return false;
	}
	pci.queueFamilyIndex = V.family;
	if (vkCreateCommandPool(V.dev, &pci, NULL, &V.pool) ||
	    (cai.commandPool = V.pool, vkAllocateCommandBuffers(V.dev, &cai, &V.cmd)) ||
	    vkCreateFence(V.dev, &fci, NULL, &V.fence)) {
		share_stop();
		return fail("no command buffer");
	}
	return true;
}

static int memory_type(uint32_t bits, VkMemoryPropertyFlags want)
{
	for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++)
		if ((bits & 1u << i) && (V.mem.memoryTypes[i].propertyFlags & want) == want)
			return (int)i;
	return -1;
}

void share_free(struct share_buf *b)
{
	if (b->buffer)
		vkDestroyBuffer(V.dev, (VkBuffer)b->buffer, NULL);
	if (b->memory)
		vkFreeMemory(V.dev, (VkDeviceMemory)b->memory, NULL);
#ifdef __ANDROID__
	if (b->native) {
		if (b->ptr)
			AHardwareBuffer_unlock(b->native, NULL);
		AHardwareBuffer_release(b->native);
	}
#endif
	memset(b, 0, sizeof(*b));
}

void share_look(struct share_buf *b)
{
#ifdef __ANDROID__
	if (!b->native)
		return;
	if (b->ptr)
		AHardwareBuffer_unlock(b->native, NULL);
	b->ptr = NULL;
	if (AHardwareBuffer_lock(b->native, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &b->ptr))
		b->ptr = NULL;
#else
	(void)b;
#endif
}

#ifdef __ANDROID__
/* Some drivers (Adreno's) export no file descriptor of memory the CPU can see,
 * but every Android can import its own buffers. GL gets a note that says which,
 * see mesa-ahb.patch. */
static bool alloc_native(struct share_buf *b, size_t size, int *fd)
{
	const AHardwareBuffer_Desc d = { .width = (uint32_t)size, .height = 1, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_BLOB,
		.usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN };
	const VkExternalMemoryBufferCreateInfo ext = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID };
	const VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ext, .size = size,
		.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
	VkAndroidHardwareBufferPropertiesANDROID prop = { VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID };
	VkImportAndroidHardwareBufferInfoANDROID imp = { VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID };
	VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp };
	struct { char magic[8]; uint64_t buffer, size; uint32_t types, pid; } note = { .magic = { 'S', 'O', 'D', 'I', 'O', 'A', 'H', 'B' } };
	VkMemoryRequirements req;
	AHardwareBuffer *ahb = NULL;
	VkDeviceMemory mem;
	VkBuffer buf;
	VkResult r;
	int type;

	memset(b, 0, sizeof(*b));
	if (AHardwareBuffer_allocate(&d, &ahb))
		return fail("no Android buffer of %zu", size);
	b->native = ahb;
	if ((r = vkGetAndroidHardwareBufferPropertiesANDROID(V.dev, ahb, &prop)) || (r = vkCreateBuffer(V.dev, &bci, NULL, &buf))) {
		share_free(b);
		return fail("Android buffer refused (%d)", r);
	}
	b->buffer = (uint64_t)buf;
	vkGetBufferMemoryRequirements(V.dev, buf, &req);
	type = memory_type(req.memoryTypeBits & prop.memoryTypeBits, 0);
	imp.buffer = ahb;
	mai.allocationSize = prop.allocationSize;
	mai.memoryTypeIndex = (uint32_t)type;
	if (type < 0 || prop.allocationSize < req.size || (r = vkAllocateMemory(V.dev, &mai, NULL, &mem))) {
		share_free(b);
		return fail("Android buffer not usable (%d, type %d, %zu of %zu)", r, type, (size_t)prop.allocationSize, (size_t)req.size);
	}
	b->memory = (uint64_t)mem;
	if ((r = vkBindBufferMemory(V.dev, buf, mem, 0))) {
		share_free(b);
		return fail("Android buffer not bound (%d)", r);
	}
	b->size = size;
	b->alloc = prop.allocationSize;
	note.buffer = (uint64_t)(uintptr_t)ahb;
	note.size = prop.allocationSize;
	note.types = prop.memoryTypeBits;
	note.pid = (uint32_t)getpid();
	*fd = memfd_create("ahb", MFD_CLOEXEC);
	if (*fd < 0 || write(*fd, &note, sizeof(note)) != sizeof(note)) {
		if (*fd >= 0)
			close(*fd);
		*fd = -1;
		share_free(b);
		return fail("no note for OpenGL");
	}
	share_look(b);
	if (!b->ptr) {
		close(*fd);
		*fd = -1;
		share_free(b);
		return fail("Android buffer not readable");
	}
	return true;
}
#endif

static bool alloc_fd(struct share_buf *b, size_t size, int *fd);

bool share_alloc(struct share_buf *b, size_t size, int *fd)
{
#ifdef __ANDROID__
	if (fd && V.native)
		return alloc_native(b, size, fd);
	if (alloc_fd(b, size, fd))
		return true;
	V.native = fd && alloc_native(b, size, fd);
	return V.native;
#else
	return alloc_fd(b, size, fd);
#endif
}

static bool alloc_fd(struct share_buf *b, size_t size, int *fd)
{
	const VkExternalMemoryBufferCreateInfo ext = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
	const VkExportMemoryAllocateInfo exp = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
	const VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, fd ? &ext : NULL, .size = size,
		.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
	VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, fd ? &exp : NULL };
	VkMemoryGetFdInfoKHR get = { VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
		.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
	VkMemoryRequirements req;
	VkBuffer buf;
	VkDeviceMemory mem;
	VkResult r[3];
	int type;

	memset(b, 0, sizeof(*b));
	if (vkCreateBuffer(V.dev, &bci, NULL, &buf))
		return fail("no buffer of %zu", size);
	b->buffer = (uint64_t)buf;
	vkGetBufferMemoryRequirements(V.dev, buf, &req);
	/* Mesa's choice for such a buffer, as both must name the same type */
	type = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
			   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = (uint32_t)type;
	if (type < 0 || vkAllocateMemory(V.dev, &mai, NULL, &mem)) {
		share_free(b);
		return fail("no memory of %zu (type %d)", (size_t)req.size, type);
	}
	b->memory = (uint64_t)mem;
	b->size = size;
	b->alloc = req.size;
	get.memory = mem;
	r[0] = vkBindBufferMemory(V.dev, buf, mem, 0);
	r[1] = r[0] ? 0 : vkMapMemory(V.dev, mem, 0, VK_WHOLE_SIZE, 0, &b->ptr);
	r[2] = r[0] || r[1] || !fd ? 0 : vkGetMemoryFdKHR(V.dev, &get, fd);
	if (r[0] || r[1] || r[2]) {
		share_free(b);
		return fail("memory cannot be shared (%d %d %d)", r[0], r[1], r[2]);
	}
	return true;
}

static void free_images(void)
{
	for (int i = 0; i < SHARE_IMAGES; i++) {
		struct image *m = &V.img[i];

		if (m->image)
			vkDestroyImage(V.dev, m->image, NULL);
		if (m->memory)
			vkFreeMemory(V.dev, m->memory, NULL);
#ifdef __ANDROID__
		if (m->native)
			AHardwareBuffer_release(m->native);
#else
		share_free(&m->out);
#endif
		memset(m, 0, sizeof(*m));
	}
	V.w = V.h = 0;
}

static bool new_image(struct image *m, uint32_t w, uint32_t h)
{
	VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
		.format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
		.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT };
	VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	uint32_t bits;
	int type;
#ifdef __ANDROID__
	const AHardwareBuffer_Desc d = { .width = w, .height = h, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
		.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT };
	const VkExternalMemoryImageCreateInfo ext = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID };
	VkAndroidHardwareBufferPropertiesANDROID prop = { VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID };
	VkMemoryDedicatedAllocateInfo ded = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
	VkImportAndroidHardwareBufferInfoANDROID imp = { VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, &ded };
	AHardwareBuffer *ahb = NULL;
	VkResult r;

	if (AHardwareBuffer_allocate(&d, &ahb))
		return fail("no graphics buffer of %ux%u", w, h);
	m->native = ahb;
	if ((r = vkGetAndroidHardwareBufferPropertiesANDROID(V.dev, ahb, &prop)))
		return fail("graphics buffer refused (%d)", r);
	ici.pNext = &ext;
	ici.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	if ((r = vkCreateImage(V.dev, &ici, NULL, &m->image)))
		return fail("vkCreateImage %d", r);
	ded.image = m->image;
	imp.buffer = ahb;
	mai.pNext = &imp;
	mai.allocationSize = prop.allocationSize;
	bits = prop.memoryTypeBits;
#else
	VkMemoryRequirements req;

	ici.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	if (vkCreateImage(V.dev, &ici, NULL, &m->image) || !share_alloc(&m->out, (size_t)w * h * 4, NULL))
		return fail("vkCreateImage");
	m->native = m->out.ptr;
	vkGetImageMemoryRequirements(V.dev, m->image, &req);
	mai.allocationSize = req.size;
	bits = req.memoryTypeBits;
#endif
	type = memory_type(bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (type < 0)
		type = memory_type(bits, 0);
	mai.memoryTypeIndex = (uint32_t)type;
	if (type < 0 || vkAllocateMemory(V.dev, &mai, NULL, &m->memory) || vkBindImageMemory(V.dev, m->image, m->memory, 0))
		return fail("graphics buffer not usable by Vulkan");
	return true;
}

void *share_copy(const struct share_buf *b, uint32_t w, uint32_t h, int *index)
{
#ifdef __ANDROID__
	const uint32_t outside = VK_QUEUE_FAMILY_FOREIGN_EXT, own = V.family;
#else
	const uint32_t outside = VK_QUEUE_FAMILY_IGNORED, own = VK_QUEUE_FAMILY_IGNORED;
#endif
	const VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	const VkSubmitInfo sub = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &V.cmd };
	const VkBufferImageCopy all = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
	/* What another device wrote, and nothing of what the image had */
	VkBufferMemoryBarrier in = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL, .dstQueueFamilyIndex = V.family,
		.buffer = (VkBuffer)b->buffer, .size = VK_WHOLE_SIZE };
	VkImageMemoryBarrier im = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
	struct image *m;
	VkResult r;

	if ((size_t)w * h * 4 > b->size)
		return NULL;
	if (V.w != w || V.h != h) {
		free_images();
		for (int i = 0; i < SHARE_IMAGES; i++)
			if (!new_image(&V.img[i], w, h)) {
				free_images();
				return NULL;
			}
		V.w = w;
		V.h = h;
	}
	*index = V.next;
	m = &V.img[V.next];
	V.next = (V.next + 1) % SHARE_IMAGES;
	im.image = m->image;
	if (vkBeginCommandBuffer(V.cmd, &begin))
		return NULL;
	vkCmdPipelineBarrier(V.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &in, 1, &im);
	vkCmdCopyBufferToImage(V.cmd, (VkBuffer)b->buffer, m->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &all);
	im.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	im.dstAccessMask = 0;
	im.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	im.newLayout = VK_IMAGE_LAYOUT_GENERAL;
	im.srcQueueFamilyIndex = own;
	im.dstQueueFamilyIndex = outside;
#ifndef __ANDROID__
	im.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
#endif
	/* And the shared memory back to where it came from */
	in.srcAccessMask = 0;
	in.dstAccessMask = 0;
	in.srcQueueFamilyIndex = V.family;
	in.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
	vkCmdPipelineBarrier(V.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 1, &in, 1, &im);
#ifndef __ANDROID__
	vkCmdCopyImageToBuffer(V.cmd, m->image, VK_IMAGE_LAYOUT_GENERAL, (VkBuffer)m->out.buffer, 1, &all);
#endif
	if (vkEndCommandBuffer(V.cmd) || vkResetFences(V.dev, 1, &V.fence))
		return NULL;
	r = vkQueueSubmit(V.queue, 1, &sub, V.fence);
	if (!r)
		r = vkWaitForFences(V.dev, 1, &V.fence, VK_TRUE, 1000000000);
	if (r) {
		fail("the copy failed (%d)", r);
		if (r == VK_TIMEOUT)
			vkDeviceWaitIdle(V.dev);
		return NULL;
	}
	return m->native;
}

void share_stop(void)
{
	if (V.dev) {
		if (vkDeviceWaitIdle) {
			vkDeviceWaitIdle(V.dev);
			free_images();
			if (V.fence)
				vkDestroyFence(V.dev, V.fence, NULL);
			if (V.pool)
				vkDestroyCommandPool(V.dev, V.pool, NULL);
		}
		vkDestroyDevice(V.dev, NULL);
	}
	if (V.inst && vkDestroyInstance)
		vkDestroyInstance(V.inst, NULL);
	V.dev = NULL;	/* the library stays: Mesa uses it as well */
	V.inst = NULL;
	V.fence = VK_NULL_HANDLE;
	V.pool = VK_NULL_HANDLE;
}
